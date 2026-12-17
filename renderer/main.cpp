#include "base/default_logger.hpp"
#include "base/log.hpp"
#include "base/span.hpp"
#include "common/config.hpp"
#include "common/error_reporter.hpp"
#include "renderer.hpp"
#include "dxguids.hpp"
#include <cstring>
#include <array>
#include <vector>
#include <Windows.h>
#include <cwchar>
#include <string>
#include <detours/detours.h>

static std::unique_ptr<jkgm::renderer> the_renderer;
static std::unique_ptr<jkgm::config> the_config;
static bool renderer_hooks_attached = false;
static bool profile_hooks_attached = false;

// Game-specific addresses for supported retail executables.
struct GameAddressProfile
{
    const char *name;
    uintptr_t read_binary;
    uintptr_t read_integer;
    uintptr_t read_boolean;
    uintptr_t display_guid_call;
    uintptr_t device_guid_call;
    uintptr_t display_mode_call;
    uintptr_t acceleration_call;
    uintptr_t device_name;
    uintptr_t acceleration_name;
    uintptr_t acceleration_ui;
    uintptr_t acceleration_callback;
    uintptr_t acceleration_element;
    uintptr_t acceleration_disabled;
    uintptr_t checkbox_draw;
    uintptr_t buffer_copy;
    uintptr_t palette_setter;
    uintptr_t menu_palette;
};

static const GameAddressProfile mots_profile = {
    "MotS",
    0x00561D10, // read_binary
    0x00561AD0, // read_integer
    0x00561C30, // read_boolean
    0x0041708C, // display_guid_call
    0x004170A6, // device_guid_call
    0x004170C0, // display_mode_call
    0x004170D9, // acceleration_call
    0x005872D0, // device_name
    0x005872EC, // acceleration_name
    0x00417757, // acceleration_ui
    0x00417900, // acceleration_callback
    0x0058603C, // acceleration_element
    0x00586064, // acceleration_disabled
    0x00563DA0, // checkbox_draw
    0x00426BD0, // buffer_copy
    0x00561EC0, // palette_setter
    0x0090FE78, // menu_palette
};

// Retail Jedi Knight 1.0.
static const GameAddressProfile jk_profile = {
    "JK",
    0x0050F340, // read_binary
    0x0050F100, // read_integer
    0x0050F260, // read_boolean
    0x0041443C, // display_guid_call
    0x00414456, // device_guid_call
    0x00414470, // display_mode_call
    0x00414489, // acceleration_call
    0x0052E790, // device_name
    0x0052E7AC, // acceleration_name
    0,          // acceleration_ui (pending)
    0,          // acceleration_callback (pending)
    0,          // acceleration_element (pending)
    0,          // acceleration_disabled (pending)
    0,          // checkbox_draw (pending)
    0,          // buffer_copy (pending)
    0,          // palette_setter (pending)
    0,          // menu_palette (pending)
};

static const GameAddressProfile *active_profile =
    nullptr;


// Retail Mysteries of the Sith registry functions.
using ReadBinary_type = int (__cdecl *)(const char *, void *, int);
using ReadInteger_type = int (__cdecl *)(const char *, int);
using ReadBoolean_type = int (__cdecl *)(const char *, int);

static ReadBinary_type TrueReadBinary = nullptr;
static ReadInteger_type TrueReadInteger = nullptr;
static ReadBoolean_type TrueReadBoolean = nullptr;

static int __cdecl HookedReadBinary(
    const char *name, void *data, int size)
{
    if(name && data && size == sizeof(GUID)) {
        if(_stricmp(name, "displayDeviceGUID") == 0) {
            ZeroMemory(data, sizeof(GUID));
            return 1;
        }

        if(_stricmp(name, "3DDeviceGUID") == 0) {
            const GUID software_device = {
                0x87051A80, 0x13FC, 0x11D1,
                {0x97, 0xC0, 0x00, 0xA0,
                 0x24, 0x29, 0x30, 0x05}
            };

            const GUID &device = the_config->jkgfxmod
                ? jkgm::ReusablePrimaryDirect3DDevice
                : software_device;

            CopyMemory(data, &device, sizeof(GUID));
            return 1;
        }
    }

    return TrueReadBinary(name, data, size);
}

static bool has_windowgui_argument();

static int __cdecl HookedReadInteger(
    const char *name, int default_value)
{
    if(name && _stricmp(name, "displayMode") == 0) {
        return the_config->jkgfxmod ? 1 : 0;
    }

    return TrueReadInteger(name, default_value);
}

static int __cdecl HookedReadBoolean(
    const char *name, int default_value)
{
    if(name && _stricmp(name, "b3DAccel") == 0) {
        return the_config->jkgfxmod ? 1 : 0;
    }

    return TrueReadBoolean(name, default_value);
}

static bool matches_code(
    uintptr_t address, const void *expected, size_t size)
{
    MEMORY_BASIC_INFORMATION mbi = {};

    if(!VirtualQuery(reinterpret_cast<void *>(address),
                     &mbi, sizeof(mbi))) {
        return false;
    }

    if(mbi.State != MEM_COMMIT ||
       mbi.Type != MEM_IMAGE ||
       mbi.AllocationBase != GetModuleHandleW(nullptr) ||
       (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
        return false;
    }

    const uintptr_t end =
        reinterpret_cast<uintptr_t>(mbi.BaseAddress)
        + mbi.RegionSize;

    if(address > end || size > end - address) {
        return false;
    }

    return std::memcmp(
        reinterpret_cast<const void *>(address),
        expected, size) == 0;
}

static bool is_supported_mots()
{
    if(reinterpret_cast<uintptr_t>(
           GetModuleHandleW(nullptr)) != 0x00400000) {
        return false;
    }

    const unsigned char display_guid_call[] = {
        0xE8, 0x7F, 0xAC, 0x14, 0x00
    };

    const unsigned char device_guid_call[] = {
        0xE8, 0x65, 0xAC, 0x14, 0x00
    };

    const unsigned char display_mode_call[] = {
        0xE8, 0x0B, 0xAA, 0x14, 0x00
    };

    const unsigned char acceleration_call[] = {
        0xE8, 0x52, 0xAB, 0x14, 0x00
    };

    const char device_name[] = "3DDeviceGUID";
    const char accel_name[] = "b3DAccel";

    return
        matches_code(mots_profile.display_guid_call, display_guid_call,
                     sizeof(display_guid_call)) &&
        matches_code(mots_profile.device_guid_call, device_guid_call,
                     sizeof(device_guid_call)) &&
        matches_code(mots_profile.display_mode_call, display_mode_call,
                     sizeof(display_mode_call)) &&
        matches_code(mots_profile.acceleration_call, acceleration_call,
                     sizeof(acceleration_call)) &&
        matches_code(mots_profile.device_name, device_name,
                     sizeof(device_name)) &&
        matches_code(mots_profile.acceleration_name, accel_name,
                     sizeof(accel_name));
}


static bool is_supported_jk()
{
    if(reinterpret_cast<uintptr_t>(
           GetModuleHandleW(nullptr)) != 0x00400000) {
        return false;
    }

    const unsigned char display_guid_call[] = {
        0xE8, 0xFF, 0xAE, 0x0F, 0x00
    };

    const unsigned char device_guid_call[] = {
        0xE8, 0xE5, 0xAE, 0x0F, 0x00
    };

    const unsigned char display_mode_call[] = {
        0xE8, 0x8B, 0xAC, 0x0F, 0x00
    };

    const unsigned char acceleration_call[] = {
        0xE8, 0xD2, 0xAD, 0x0F, 0x00
    };

    const char device_name[] = "3DDeviceGUID";
    const char accel_name[] = "b3DAccel";

    return
        matches_code(jk_profile.display_guid_call,
                     display_guid_call,
                     sizeof(display_guid_call)) &&
        matches_code(jk_profile.device_guid_call,
                     device_guid_call,
                     sizeof(device_guid_call)) &&
        matches_code(jk_profile.display_mode_call,
                     display_mode_call,
                     sizeof(display_mode_call)) &&
        matches_code(jk_profile.acceleration_call,
                     acceleration_call,
                     sizeof(acceleration_call)) &&
        matches_code(jk_profile.device_name,
                     device_name,
                     sizeof(device_name)) &&
        matches_code(jk_profile.acceleration_name,
                     accel_name,
                     sizeof(accel_name));
}

static const GameAddressProfile *detect_game_profile()
{
    if(is_supported_mots()) {
        return &mots_profile;
    }

    if(is_supported_jk()) {
        return &jk_profile;
    }

    return nullptr;
}


// Native MotS windowed software display selection.
static constexpr uintptr_t mots_windowed_patch_address =
    0x004173D0;

static const unsigned char mots_windowed_original[] = {
    0xB9, 0x42, 0x00, 0x00, 0x00
};

static bool mots_windowed_patch_installed = false;

static bool readable_display_memory(
    const void *data, size_t size)
{
    if(!data || !size) {
        return false;
    }

    MEMORY_BASIC_INFORMATION mbi = {};

    if(!VirtualQuery(data, &mbi, sizeof(mbi)) ||
       mbi.State != MEM_COMMIT ||
       (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
        return false;
    }

    const uintptr_t address =
        reinterpret_cast<uintptr_t>(data);

    const uintptr_t end =
        reinterpret_cast<uintptr_t>(mbi.BaseAddress)
        + mbi.RegionSize;

    return address <= end && size <= end - address;
}

static unsigned read_display_field(
    const unsigned char *data, size_t offset)
{
    unsigned value = 0;
    std::memcpy(&value, data + offset, sizeof(value));
    return value;
}

static void __cdecl select_mots_windowed_device()
{
    const auto *environment =
        *reinterpret_cast<unsigned char **>(0x005B11A0);

    if(!readable_display_memory(environment, 8)) {
        LOG_DEBUG("MotS windowed: invalid display environment");
        return;
    }

    const unsigned count =
        read_display_field(environment, 0);

    const auto *devices =
        reinterpret_cast<const unsigned char *>(
            read_display_field(environment, 4));

    constexpr size_t device_size = 0x2A8;
    constexpr size_t mode_size = 0x54;

    if(count == 0 || count > 128 ||
       !readable_display_memory(
           devices, count * device_size)) {
        LOG_DEBUG("MotS windowed: invalid device array");
        return;
    }

    for(unsigned i = 0; i < count; ++i) {
        const auto *device = devices + i * device_size;

        const char *description =
            reinterpret_cast<const char *>(device + 0x80);

        if(_strnicmp(description,
                    "DIBsection windowed display",
                    128) != 0) {
            continue;
        }

        const unsigned mode_count =
            read_display_field(device, 0x298);

        const auto *modes =
            reinterpret_cast<const unsigned char *>(
                read_display_field(device, 0x29C));

        if(mode_count == 0 || mode_count > 4096 ||
           !readable_display_memory(
               modes, mode_count * mode_size)) {
            LOG_DEBUG("MotS windowed: invalid DIBsection modes");
            return;
        }

        for(unsigned j = 0; j < mode_count; ++j) {
            const auto *mode = modes + j * mode_size;

            const unsigned width =
                read_display_field(mode, 0x08);

            const unsigned height =
                read_display_field(mode, 0x0C);

            const unsigned bpp =
                read_display_field(mode, 0x20);

            if(width != 640 || height != 480 || bpp != 8) {
                continue;
            }

            // Select the native DIBsection driver and mode.
            *reinterpret_cast<unsigned *>(0x00941B80) = i;
            *reinterpret_cast<unsigned *>(0x00941B84) = j;

            // Native software rendering uses device sentinel 0x45.
            *reinterpret_cast<unsigned *>(0x00941B88) = 0x45;

            std::memcpy(
                reinterpret_cast<void *>(0x00941B8C),
                device + 0x288, sizeof(GUID));

            std::memcpy(
                reinterpret_cast<void *>(0x00941B9C),
                reinterpret_cast<const void *>(0x0057AC10),
                sizeof(GUID));

            *reinterpret_cast<unsigned *>(0x00941BAC) = 0;

            LOG_DEBUG("MotS windowed: DIBsection 640x480x8 selected");
            return;
        }

        LOG_DEBUG("MotS windowed: compatible DIBsection mode not found");
        return;
    }

    LOG_DEBUG("MotS windowed: DIBsection driver not found");
}

// The original instruction is MOV ECX, 0x42.
// Execute it after selecting the native windowed display.
static __declspec(naked) void mots_windowed_selection_stub()
{
    __asm {
        pushfd
        pushad
        call select_mots_windowed_device
        popad
        popfd
        mov ecx, 42h
        push 004173D5h
        ret
    }
}

// Lock the acceleration checkbox for either rendering profile.
// Only patch verified retail MotS instructions.
static bool write_mots_code(
    uintptr_t address, const void *data, size_t size)
{
    void *target = reinterpret_cast<void *>(address);
    DWORD old_protect = 0;

    if(!VirtualProtect(target, size,
                       PAGE_EXECUTE_READWRITE, &old_protect)) {
        return false;
    }

    std::memcpy(target, data, size);

    BOOL flushed = FlushInstructionCache(
        GetCurrentProcess(), target, size);

    DWORD unused = 0;
    BOOL restored = VirtualProtect(
        target, size, old_protect, &unused);

    return flushed != FALSE && restored != FALSE;
}



// Runtime MotS FOV configuration.
// Based on lawadr/jkfov (MIT), commit
// 861b9ecf06600a23b86d9feed53c9baf07856f4c.
// See LICENSE-jkfov.txt.

struct MotsFovPatch
{
    uintptr_t address;
    size_t size;
    unsigned char original[26];
    unsigned char replacement[26];
    unsigned char backup[26];
};

static MotsFovPatch mots_fov_patches[] = {
    {0x00512D6E, 1, {0xB4}, {}, {}},
    {0x00512D8F, 1, {0xB4}, {}, {}},
    {0x00512DCE, 1, {0xB4}, {}, {}},
    {0x00512DEF, 1, {0xB4}, {}, {}},
    {0x00512E10, 1, {0xB4}, {}, {}},
    {0x00512E31, 1, {0xB4}, {}, {}},

    {
        0x0051368B, 26,
        {
            0x8B, 0x48, 0x20,
            0x8B, 0x50, 0x18,
            0x2B, 0xCA,
            0x89, 0x4C, 0x24, 0x08,
            0xDB, 0x44, 0x24, 0x08,
            0xD8, 0x0D, 0x20, 0xAE, 0x57, 0x00,
            0xD9, 0x54, 0x24, 0x08
        },
        {},
        {}
    },

    {0x0054B3A3, 1, {0xB4}, {}, {}},

    {
        0x0054B3AC, 5,
        {0xE8, 0x5F, 0xC8, 0xEF, 0xFF},
        {},
        {}
    },

    {0x0057C19E, 2, {0x00, 0x00}, {}, {}}
};

static constexpr unsigned char mots_fov_projection[] = {
    0xD9, 0x05, 0x9C, 0xC1, 0x57, 0x00,
    0xD9, 0x5C, 0x24, 0x08,
    0xD9, 0x05, 0x20, 0xAE, 0x57, 0x00,
    0x90, 0x90, 0x90, 0x90, 0x90,
    0x90, 0x90, 0x90, 0x90, 0x90
};

// Projection constants generated using the same rounding
// algorithm as the MotS Compatibility Patcher.
static constexpr unsigned char mots_fov_constants[38][2] = {
    {0x00, 0x3F}, // 90
    {0x02, 0x3F}, // 91
    {0x05, 0x3F}, // 92
    {0x07, 0x3F}, // 93
    {0x09, 0x3F}, // 94
    {0x0C, 0x3F}, // 95
    {0x0E, 0x3F}, // 96
    {0x11, 0x3F}, // 97
    {0x13, 0x3F}, // 98
    {0x16, 0x3F}, // 99
    {0x19, 0x3F}, // 100
    {0x1B, 0x3F}, // 101
    {0x1E, 0x3F}, // 102
    {0x21, 0x3F}, // 103
    {0x24, 0x3F}, // 104
    {0x27, 0x3F}, // 105
    {0x2A, 0x3F}, // 106
    {0x2D, 0x3F}, // 107
    {0x30, 0x3F}, // 108
    {0x33, 0x3F}, // 109
    {0x37, 0x3F}, // 110
    {0x3A, 0x3F}, // 111
    {0x3E, 0x3F}, // 112
    {0x41, 0x3F}, // 113
    {0x45, 0x3F}, // 114
    {0x49, 0x3F}, // 115
    {0x4D, 0x3F}, // 116
    {0x51, 0x3F}, // 117
    {0x55, 0x3F}, // 118
    {0x59, 0x3F}, // 119
    {0x5E, 0x3F}, // 120
    {0x62, 0x3F}, // 121
    {0x67, 0x3F}, // 122
    {0x6C, 0x3F}, // 123
    {0x71, 0x3F}, // 124
    {0x76, 0x3F}, // 125
    {0x7B, 0x3F}, // 126
    {0x80, 0x3F}, // 127
};

static bool mots_fov_installed = false;
static bool mots_fov_rollback_failed = false;

static void prepare_mots_fov(int fov)
{
    for(auto &patch : mots_fov_patches) {
        if(patch.size == 1) {
            patch.replacement[0] =
                static_cast<unsigned char>(fov * 2);
        }
        else if(patch.address == 0x0051368B) {
            std::memcpy(
                patch.replacement,
                mots_fov_projection,
                sizeof(mots_fov_projection));
        }
        else if(patch.address == 0x0054B3AC) {
            std::memset(
                patch.replacement, 0x90, patch.size);
        }
        else if(patch.address == 0x0057C19E) {
            std::memcpy(
                patch.replacement,
                mots_fov_constants[fov - 90],
                patch.size);
        }
    }
}

static bool matches_mots_fov(bool original)
{
    for(const auto &patch : mots_fov_patches) {
        if(!matches_code(
               patch.address,
               original
                   ? patch.original
                   : patch.replacement,
               patch.size)) {
            return false;
        }
    }

    return true;
}

static bool recognize_mots_fov()
{
    // The projection patch writes only the upper half of
    // a four-byte floating-point constant.
    const unsigned char projection_low_word[] = {
        0x00, 0x00
    };

    if(!matches_code(
           0x0057C19C,
           projection_low_word,
           sizeof(projection_low_word))) {
        return false;
    }

    // Accept the complete original instruction set.
    if(matches_mots_fov(true)) {
        return true;
    }

    // Also accept a complete permanent FOV patch
    // generated by the Compatibility Patcher.
    for(int fov = 90; fov <= 127; ++fov) {
        prepare_mots_fov(fov);

        if(matches_mots_fov(false)) {
            return true;
        }
    }

    // Reject mixed or unknown instruction sets.
    return false;
}

// Dedicated page transaction for the MotS FOV patch.
// Keep the shared write_mots_code helper unchanged.

struct MotsFovPage
{
    uintptr_t address;
    DWORD original_protection;
    bool writable;
};

static constexpr size_t mots_fov_patch_count =
    sizeof(mots_fov_patches) / sizeof(mots_fov_patches[0]);

struct MotsFovTransaction
{
    // Each patch can span at most two ordinary memory pages.
    std::array<MotsFovPage, mots_fov_patch_count * 2> pages = {};
    size_t count = 0;
    size_t page_size = 0;
};

static bool collect_mots_fov_pages(MotsFovTransaction &tx)
{
    SYSTEM_INFO info = {};
    GetSystemInfo(&info);

    tx.page_size = info.dwPageSize;

    if(tx.page_size < 26) {
        return false;
    }

    for(const auto &patch : mots_fov_patches) {
        const uintptr_t first =
            patch.address - patch.address % tx.page_size;

        const uintptr_t last_byte =
            patch.address + patch.size - 1;

        const uintptr_t last =
            last_byte - last_byte % tx.page_size;

        for(uintptr_t address = first;
            address <= last;
            address += tx.page_size) {

            bool found = false;

            for(size_t i = 0; i < tx.count; ++i) {
                if(tx.pages[i].address == address) {
                    found = true;
                    break;
                }
            }

            if(found) {
                continue;
            }

            if(tx.count >= tx.pages.size()) {
                return false;
            }

            MEMORY_BASIC_INFORMATION mbi = {};

            if(!VirtualQuery(
                   reinterpret_cast<void *>(address),
                   &mbi, sizeof(mbi)) ||
               mbi.State != MEM_COMMIT ||
               mbi.Type != MEM_IMAGE ||
               mbi.AllocationBase != GetModuleHandleW(nullptr) ||
               (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) {
                return false;
            }

            tx.pages[tx.count++] = {
                address,
                mbi.Protect,
                false
            };
        }
    }

    return tx.count != 0;
}

static bool acquire_mots_fov_pages(MotsFovTransaction &tx)
{
    for(size_t i = 0; i < tx.count; ++i) {
        auto &page = tx.pages[i];

        if(page.writable) {
            continue;
        }

        DWORD previous = 0;

        if(!VirtualProtect(
               reinterpret_cast<void *>(page.address),
               tx.page_size,
               PAGE_EXECUTE_READWRITE,
               &previous)) {
            return false;
        }

        page.writable = true;

        // Do not overwrite the saved original protection.
        // A mismatch indicates an unexpected external change.
        if(previous != page.original_protection) {
            return false;
        }
    }

    return true;
}

static bool restore_mots_fov_pages(MotsFovTransaction &tx)
{
    bool success = true;

    for(size_t i = tx.count; i > 0; --i) {
        auto &page = tx.pages[i - 1];

        if(!page.writable) {
            continue;
        }

        DWORD previous = 0;

        if(!VirtualProtect(
               reinterpret_cast<void *>(page.address),
               tx.page_size,
               page.original_protection,
               &previous)) {
            success = false;
            continue;
        }

        page.writable = false;
    }

    return success;
}

static bool verify_mots_fov_pages(
    const MotsFovTransaction &tx)
{
    for(size_t i = 0; i < tx.count; ++i) {
        const auto &page = tx.pages[i];

        MEMORY_BASIC_INFORMATION mbi = {};

        if(!VirtualQuery(
               reinterpret_cast<void *>(page.address),
               &mbi, sizeof(mbi)) ||
           mbi.State != MEM_COMMIT ||
           mbi.Type != MEM_IMAGE ||
           mbi.AllocationBase != GetModuleHandleW(nullptr) ||
           mbi.Protect != page.original_protection) {
            return false;
        }
    }

    return true;
}

static void write_mots_fov_bytes(bool backup)
{
    for(const auto &patch : mots_fov_patches) {
        std::memcpy(
            reinterpret_cast<void *>(patch.address),
            backup ? patch.backup : patch.replacement,
            patch.size);
    }
}

static bool verify_mots_fov_bytes(bool backup)
{
    for(const auto &patch : mots_fov_patches) {
        if(!matches_code(
               patch.address,
               backup ? patch.backup : patch.replacement,
               patch.size)) {
            return false;
        }
    }

    return true;
}

static bool flush_mots_fov_bytes()
{
    bool success = true;

    for(const auto &patch : mots_fov_patches) {
        if(!FlushInstructionCache(
               GetCurrentProcess(),
               reinterpret_cast<void *>(patch.address),
               patch.size)) {
            success = false;
        }
    }

    return success;
}

// Apply either the configured FOV or the saved executable
// bytes. If the operation fails, recover the preceding state.
static bool transact_mots_fov(bool restore_backup)
{
    MotsFovTransaction tx;

    if(!collect_mots_fov_pages(tx)) {
        LOG_ERROR("MotS FOV: page validation failed");
        return false;
    }

    if(!acquire_mots_fov_pages(tx)) {
        const bool restored = restore_mots_fov_pages(tx);
        const bool verified = verify_mots_fov_pages(tx);

        if(!restored || !verified) {
            mots_fov_rollback_failed = true;
        }

        LOG_ERROR("MotS FOV: page acquisition failed");
        return false;
    }

    // Every affected page is writable before any byte changes.
    write_mots_fov_bytes(restore_backup);

    const bool flushed = flush_mots_fov_bytes();
    const bool bytes_valid =
        verify_mots_fov_bytes(restore_backup);

    const bool protections_restored =
        restore_mots_fov_pages(tx);

    const bool protections_valid =
        verify_mots_fov_pages(tx);

    if(flushed && bytes_valid &&
       protections_restored && protections_valid) {

        LOG_DEBUG(
            "MotS FOV: transaction verified; pages: ",
            static_cast<int>(tx.count));

        return true;
    }

    LOG_ERROR("MotS FOV: transaction failed; rolling back");

    // Reacquire all pages while retaining their original
    // protection flags from the beginning of the transaction.
    const bool reacquired = acquire_mots_fov_pages(tx);

    bool rollback_flushed = false;
    bool rollback_bytes_valid = false;

    if(reacquired) {
        write_mots_fov_bytes(!restore_backup);

        rollback_flushed = flush_mots_fov_bytes();
        rollback_bytes_valid =
            verify_mots_fov_bytes(!restore_backup);
    }

    const bool rollback_protections_restored =
        restore_mots_fov_pages(tx);

    const bool rollback_protections_valid =
        verify_mots_fov_pages(tx);

    if(!reacquired ||
       !rollback_flushed ||
       !rollback_bytes_valid ||
       !rollback_protections_restored ||
       !rollback_protections_valid) {

        mots_fov_rollback_failed = true;

        LOG_ERROR(
            "MotS FOV: transaction rollback failed");
    }
    else {
        LOG_DEBUG("MotS FOV: transaction rollback verified");
    }

    return false;
}

static bool install_mots_fov(int fov)
{
    if(active_profile != &mots_profile ||
       fov < 90 || fov > 127 ||
       mots_fov_installed) {
        return false;
    }

    if(!recognize_mots_fov()) {
        LOG_WARNING(
            "MotS FOV: unrecognized instruction set");
        return false;
    }

    prepare_mots_fov(fov);

    for(auto &patch : mots_fov_patches) {
        std::memcpy(
            patch.backup,
            reinterpret_cast<const void *>(patch.address),
            patch.size);
    }

    if(!transact_mots_fov(false)) {
        return false;
    }

    mots_fov_installed = true;
    return true;
}

static void uninstall_mots_fov()
{
    if(!mots_fov_installed) {
        return;
    }

    if(!verify_mots_fov_bytes(false)) {
        LOG_ERROR(
            "MotS FOV: unexpected instructions during restoration");
        return;
    }

    if(!transact_mots_fov(true)) {
        LOG_ERROR("MotS FOV: restoration failed");
        return;
    }

    mots_fov_installed = false;
}

static void configure_mots_fov()
{
    auto selected = the_config->fov;

    if(has_windowgui_argument() &&
       the_config->windowed_fov.has_value()) {
        selected = the_config->windowed_fov;
    }

    if(!selected.has_value()) {
        LOG_DEBUG(
            "MotS FOV: preserving executable FOV");
        return;
    }

    if(active_profile != &mots_profile) {
        LOG_WARNING(
            "Runtime FOV unsupported for this executable");
        return;
    }

    if(install_mots_fov(*selected)) {
        LOG_DEBUG("MotS runtime FOV: ", *selected);
    }
    else {
        LOG_ERROR("MotS runtime FOV installation failed");
    }
}

static bool install_mots_windowed_selection()
{
    if(!matches_code(
           mots_windowed_patch_address,
           mots_windowed_original,
           sizeof(mots_windowed_original))) {
        return false;
    }

    unsigned char patch[5] = {0xE9, 0, 0, 0, 0};

    const uint32_t relative =
        static_cast<uint32_t>(
            reinterpret_cast<uintptr_t>(
                mots_windowed_selection_stub)
            - (mots_windowed_patch_address + 5));

    std::memcpy(patch + 1, &relative, sizeof(relative));

    if(!write_mots_code(
           mots_windowed_patch_address,
           patch, sizeof(patch))) {
        write_mots_code(
            mots_windowed_patch_address,
            mots_windowed_original,
            sizeof(mots_windowed_original));
        return false;
    }

    mots_windowed_patch_installed = true;
    return true;
}

static void uninstall_mots_windowed_selection()
{
    if(!mots_windowed_patch_installed) {
        return;
    }

    write_mots_code(
        mots_windowed_patch_address,
        mots_windowed_original,
        sizeof(mots_windowed_original));

    mots_windowed_patch_installed = false;
}

static const unsigned char acceleration_ui_original[] = {
    0x8B, 0x15, 0xA4, 0x11, 0x5B, 0x00
};

static const unsigned char acceleration_ui_locked[] = {
    0x8B, 0x15, 0xA4, 0x11, 0x5B, 0x00
};

static const unsigned char acceleration_callback_original[] = {
    0x8B, 0x44, 0x24, 0x14
};

static const unsigned char acceleration_callback_locked[] = {
    0x31, 0xC0, 0xC3, 0x90
};

static bool acceleration_locked = false;

static const unsigned char acceleration_interactive[] = {
    0x00, 0x00, 0x00, 0x00
};

static const unsigned char acceleration_noninteractive[] = {
    0x01, 0x00, 0x00, 0x00
};

static bool lock_mots_acceleration()
{
    if(!matches_code(
           active_profile->acceleration_ui, acceleration_ui_original,
           sizeof(acceleration_ui_original)) ||
       !matches_code(
           active_profile->acceleration_callback, acceleration_callback_original,
           sizeof(acceleration_callback_original))) {
        return false;
    }

    if(!write_mots_code(
           active_profile->acceleration_ui, acceleration_ui_locked,
           sizeof(acceleration_ui_locked))) {
        write_mots_code(
            active_profile->acceleration_ui, acceleration_ui_original,
            sizeof(acceleration_ui_original));
        return false;
    }

    if(!write_mots_code(
           active_profile->acceleration_callback, acceleration_callback_locked,
           sizeof(acceleration_callback_locked))) {
        write_mots_code(
            active_profile->acceleration_callback, acceleration_callback_original,
            sizeof(acceleration_callback_original));

        write_mots_code(
            active_profile->acceleration_ui, acceleration_ui_original,
            sizeof(acceleration_ui_original));

        return false;
    }

    // Preserve visibility while disabling menu interaction.
    if(!matches_code(
           active_profile->acceleration_disabled, acceleration_interactive,
           sizeof(acceleration_interactive)) ||
       !write_mots_code(
           active_profile->acceleration_disabled, acceleration_noninteractive,
           sizeof(acceleration_noninteractive))) {

        write_mots_code(
            active_profile->acceleration_ui, acceleration_ui_original,
            sizeof(acceleration_ui_original));

        write_mots_code(
            active_profile->acceleration_callback, acceleration_callback_original,
            sizeof(acceleration_callback_original));

        return false;
    }

    acceleration_locked = true;
    return true;
}

static void unlock_mots_acceleration()
{
    if(!acceleration_locked) {
        return;
    }

    write_mots_code(
        active_profile->acceleration_ui, acceleration_ui_original,
        sizeof(acceleration_ui_original));

    write_mots_code(
        active_profile->acceleration_callback, acceleration_callback_original,
        sizeof(acceleration_callback_original));

    write_mots_code(
        active_profile->acceleration_disabled, acceleration_interactive,
        sizeof(acceleration_interactive));

    acceleration_locked = false;
}

// Disabled appearance for the MotS acceleration checkbox.
using CheckBoxDraw_type = void (__cdecl *)(
    void *, void *, void *, int);

using VBufferCopy_type = int (__cdecl *)(
    void *, void *, int, int, void *, int);

static CheckBoxDraw_type TrueCheckBoxDraw = nullptr;
static VBufferCopy_type TrueVBufferCopy = nullptr;

static bool checkbox_appearance_attached = false;
static bool drawing_acceleration_checkbox = false;
// Brightness of disabled checkbox foreground artwork.
static constexpr int disabled_brightness = 50;

static std::array<unsigned char, 256> disabled_palette_map;
static std::array<unsigned char, 768> cached_menu_palette;
static bool disabled_palette_valid = false;

static unsigned read_buffer_field(
    const void *buffer, size_t offset)
{
    unsigned value = 0;

    if(buffer) {
        std::memcpy(
            &value,
            static_cast<const unsigned char *>(buffer) + offset,
            sizeof(value));
    }

    return value;
}

// Find the nearest darker color in the active menu palette.
// Index zero is reserved for transparent bitmap pixels.
static void update_disabled_palette()
{
    const auto *palette =
        reinterpret_cast<const unsigned char *>(active_profile->menu_palette);

    if(disabled_palette_valid &&
       std::memcmp(cached_menu_palette.data(),
                   palette, 768) == 0) {
        return;
    }

    std::memcpy(cached_menu_palette.data(), palette, 768);

    disabled_palette_map[0] = 0;

    for(int i = 1; i < 256; ++i) {
        const int r =
            palette[i * 3] * disabled_brightness / 100;
        const int g =
            palette[i * 3 + 1] * disabled_brightness / 100;
        const int b =
            palette[i * 3 + 2] * disabled_brightness / 100;

        int best_index = i;
        int best_distance = 0x7FFFFFFF;

        for(int j = 1; j < 256; ++j) {
            const int dr = r - palette[j * 3];
            const int dg = g - palette[j * 3 + 1];
            const int db = b - palette[j * 3 + 2];

            const int distance =
                dr * dr + dg * dg + db * db;

            if(distance < best_distance) {
                best_distance = distance;
                best_index = j;
            }
        }

        disabled_palette_map[i] =
            static_cast<unsigned char>(best_index);
    }

    disabled_palette_valid = true;
}

// Restore shared bitmap pixels immediately after drawing.
class ScopedDisabledBitmap
{
    unsigned char *pixels = nullptr;
    std::vector<unsigned char> original;

public:
    explicit ScopedDisabledBitmap(void *buffer)
    {
        if(!buffer ||
           read_buffer_field(buffer, 0x00) != 0 ||
           read_buffer_field(buffer, 0x24) != 8 ||
           read_buffer_field(buffer, 0x60) != 0) {
            return;
        }

        const unsigned width =
            read_buffer_field(buffer, 0x0C);

        const unsigned height =
            read_buffer_field(buffer, 0x10);

        const unsigned stride =
            read_buffer_field(buffer, 0x1C);

        if(width == 0 || height == 0 ||
           width > 4096 || height > 256 ||
           stride < width || stride > 8192) {
            return;
        }

        const size_t size =
            static_cast<size_t>(stride) * height;

        auto *data = reinterpret_cast<unsigned char *>(
            read_buffer_field(buffer, 0x5C));

        if(!data) {
            return;
        }

        MEMORY_BASIC_INFORMATION mbi = {};

        if(!VirtualQuery(data, &mbi, sizeof(mbi)) ||
           mbi.State != MEM_COMMIT ||
           (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) {
            return;
        }

        const DWORD protection = mbi.Protect & 0xFF;

        if(protection != PAGE_READWRITE &&
           protection != PAGE_WRITECOPY &&
           protection != PAGE_EXECUTE_READWRITE &&
           protection != PAGE_EXECUTE_WRITECOPY) {
            return;
        }

        const uintptr_t address =
            reinterpret_cast<uintptr_t>(data);

        const uintptr_t end =
            reinterpret_cast<uintptr_t>(mbi.BaseAddress)
            + mbi.RegionSize;

        if(address > end || size > end - address) {
            return;
        }

        update_disabled_palette();

        original.assign(data, data + size);
        pixels = data;

        for(unsigned y = 0; y < height; ++y) {
            for(unsigned x = 0; x < width; ++x) {
                const size_t offset =
                    static_cast<size_t>(y) * stride + x;

                pixels[offset] =
                    disabled_palette_map[pixels[offset]];
            }
        }
    }

    ~ScopedDisabledBitmap()
    {
        if(pixels) {
            std::memcpy(
                pixels, original.data(), original.size());
        }
    }

    ScopedDisabledBitmap(
        const ScopedDisabledBitmap &) = delete;

    ScopedDisabledBitmap &operator=(
        const ScopedDisabledBitmap &) = delete;
};

static void __cdecl HookedCheckBoxDraw(
    void *element, void *menu, void *buffer, int redraw)
{
    const bool previous = drawing_acceleration_checkbox;

    drawing_acceleration_checkbox =
        reinterpret_cast<uintptr_t>(element) == active_profile->acceleration_element;

    TrueCheckBoxDraw(element, menu, buffer, redraw);

    drawing_acceleration_checkbox = previous;
}

static int __cdecl HookedVBufferCopy(
    void *destination, void *source,
    int x, int y, void *rect, int flags)
{
    if(drawing_acceleration_checkbox &&
       flags == 1 &&
       source != destination &&
       destination &&
       (read_buffer_field(destination, 0x00) == 0 ||
        read_buffer_field(destination, 0x00) == 1) &&
       read_buffer_field(destination, 0x24) == 8) {

        ScopedDisabledBitmap disabled(source);

        return TrueVBufferCopy(
            destination, source, x, y, rect, flags);
    }

    return TrueVBufferCopy(
        destination, source, x, y, rect, flags);
}

static bool attach_checkbox_appearance()
{
    const unsigned char checkbox_signature[] = {
        0x8B, 0x44, 0x24, 0x10,
        0x83, 0xEC, 0x10
    };

    const unsigned char copy_signature[] = {
        0x8B, 0x44, 0x24, 0x08,
        0x83, 0x38, 0x00
    };

    const unsigned char palette_signature[] = {
        0x56, 0x8B, 0x74, 0x24, 0x08,
        0x57, 0xB9, 0xC0, 0x00, 0x00, 0x00,
        0xBF, 0x78, 0xFE, 0x90, 0x00
    };

    if(!matches_code(
           active_profile->palette_setter, palette_signature,
           sizeof(palette_signature)) ||
       !matches_code(
           active_profile->checkbox_draw, checkbox_signature,
           sizeof(checkbox_signature)) ||
       !matches_code(
           active_profile->buffer_copy, copy_signature,
           sizeof(copy_signature))) {
        return false;
    }

    TrueCheckBoxDraw =
        reinterpret_cast<CheckBoxDraw_type>(active_profile->checkbox_draw);

    TrueVBufferCopy =
        reinterpret_cast<VBufferCopy_type>(active_profile->buffer_copy);

    if(DetourTransactionBegin() != NO_ERROR) {
        return false;
    }

    if(DetourUpdateThread(GetCurrentThread()) != NO_ERROR ||
       DetourAttach(&(PVOID &)TrueCheckBoxDraw,
                    HookedCheckBoxDraw) != NO_ERROR ||
       DetourAttach(&(PVOID &)TrueVBufferCopy,
                    HookedVBufferCopy) != NO_ERROR) {
        DetourTransactionAbort();
        return false;
    }

    return DetourTransactionCommit() == NO_ERROR;
}

static void detach_checkbox_appearance()
{
    if(!checkbox_appearance_attached) {
        return;
    }

    if(DetourTransactionBegin() != NO_ERROR) {
        return;
    }

    if(DetourUpdateThread(GetCurrentThread()) != NO_ERROR ||
       DetourDetach(&(PVOID &)TrueCheckBoxDraw,
                    HookedCheckBoxDraw) != NO_ERROR ||
       DetourDetach(&(PVOID &)TrueVBufferCopy,
                    HookedVBufferCopy) != NO_ERROR) {
        DetourTransactionAbort();
        return;
    }

    if(DetourTransactionCommit() == NO_ERROR) {
        checkbox_appearance_attached = false;
    }
}

static bool attach_profile_hooks()
{
    TrueReadBinary =
        reinterpret_cast<ReadBinary_type>(active_profile->read_binary);
    TrueReadInteger =
        reinterpret_cast<ReadInteger_type>(active_profile->read_integer);
    TrueReadBoolean =
        reinterpret_cast<ReadBoolean_type>(active_profile->read_boolean);

    if(DetourTransactionBegin() != NO_ERROR) {
        return false;
    }

    if(DetourUpdateThread(GetCurrentThread()) != NO_ERROR ||
       DetourAttach(&(PVOID &)TrueReadBinary,
                    HookedReadBinary) != NO_ERROR ||
       DetourAttach(&(PVOID &)TrueReadInteger,
                    HookedReadInteger) != NO_ERROR ||
       DetourAttach(&(PVOID &)TrueReadBoolean,
                    HookedReadBoolean) != NO_ERROR) {
        DetourTransactionAbort();
        return false;
    }

    return DetourTransactionCommit() == NO_ERROR;
}

static void detach_profile_hooks()
{
    if(DetourTransactionBegin() != NO_ERROR) {
        return;
    }

    if(DetourUpdateThread(GetCurrentThread()) != NO_ERROR ||
       DetourDetach(&(PVOID &)TrueReadBinary,
                    HookedReadBinary) != NO_ERROR ||
       DetourDetach(&(PVOID &)TrueReadInteger,
                    HookedReadInteger) != NO_ERROR ||
       DetourDetach(&(PVOID &)TrueReadBoolean,
                    HookedReadBoolean) != NO_ERROR) {
        DetourTransactionAbort();
        return;
    }

    DetourTransactionCommit();
}

// Determine display mode from the game's command line.
// Avoid Shell32 calls during DLL_PROCESS_ATTACH.
static bool has_windowgui_argument()
{
    const wchar_t *p = GetCommandLineW();
    bool first_argument = true;

    while(*p) {
        while(*p == L' ' || *p == L'\t') {
            ++p;
        }

        if(!*p) {
            break;
        }

        std::wstring argument;
        bool quoted = false;

        while(*p) {
            if(!quoted && (*p == L' ' || *p == L'\t')) {
                break;
            }

            if(*p == L'"') {
                quoted = !quoted;
                ++p;
                continue;
            }

            argument.push_back(*p++);
        }

        if(first_argument) {
            first_argument = false;
            continue;
        }

        if(_wcsicmp(argument.c_str(), L"-windowgui") == 0 ||
           _wcsicmp(argument.c_str(), L"/windowgui") == 0) {
            return true;
        }
    }

    return false;
}

// DirectX hooks

using DirectDrawCreate_type = HRESULT(WINAPI *)(GUID *lpGUID,
                                                LPDIRECTDRAW *lplpDD,
                                                IUnknown *pUnkOuter);
static DirectDrawCreate_type TrueDirectDrawCreate = nullptr;
HRESULT WINAPI HookedDirectDrawCreate(GUID *lpGUID, LPDIRECTDRAW *lplpDD, IUnknown *pUnkOuter)
{
    LOG_DEBUG("DirectDrawCreate hook called");
    *lplpDD = the_renderer->get_directdraw();
    return DD_OK;
}

using DirectDrawEnumerateA_type = HRESULT(WINAPI *)(LPDDENUMCALLBACKA lpCallback, LPVOID lpContext);
static DirectDrawEnumerateA_type TrueDirectDrawEnumerateA = nullptr;
HRESULT WINAPI HookedDirectDrawEnumerateA(LPDDENUMCALLBACKA lpCallback, LPVOID lpContext)
{
    LOG_DEBUG("DirectDrawEnumerateA hook called");
    return the_renderer->enumerate_devices(lpCallback, lpContext);
}

// Win32 API hooks

using CreateWindowExA_type = HWND(WINAPI *)(DWORD dwExStyle,
                                            LPCSTR lpClassName,
                                            LPCSTR lpWindowName,
                                            DWORD dwStyle,
                                            int X,
                                            int Y,
                                            int nWidth,
                                            int nHeight,
                                            HWND hWndParent,
                                            HMENU hMenu,
                                            HINSTANCE hInstance,
                                            LPVOID lpParam);

static CreateWindowExA_type TrueCreateWindowExA = nullptr;

static bool main_window_seen = false;
static HWND jk_window = NULL;
static std::string const jk_window_class_name = "wKernel";

HWND WINAPI HookedCreateWindowExA(DWORD dwExStyle,
                                  LPCSTR lpClassName,
                                  LPCSTR lpWindowName,
                                  DWORD dwStyle,
                                  int X,
                                  int Y,
                                  int nWidth,
                                  int nHeight,
                                  HWND hWndParent,
                                  HMENU hMenu,
                                  HINSTANCE hInstance,
                                  LPVOID lpParam)
{
    if(!main_window_seen) {
        LOG_DEBUG("CreateWindowExA hook called");
    }

    auto rv = TrueCreateWindowExA(dwExStyle,
                                  lpClassName,
                                  lpWindowName,
                                  dwStyle,
                                  X,
                                  Y,
                                  nWidth,
                                  nHeight,
                                  hWndParent,
                                  hMenu,
                                  hInstance,
                                  lpParam);

    if(!main_window_seen && jk_window_class_name == lpClassName) {
        LOG_DEBUG("Detected main window creation");
        main_window_seen = true;

        the_renderer->initialize(hInstance, rv);
    }

    return rv;
}

static HBITMAP const phony_dibsection_bitmap = (HBITMAP)0x70FFFF10;
static std::array<char, 640 * 480> phony_dibsection_memory;

using CreateDIBSection_type = HBITMAP(WINAPI *)(HDC hDC,
                                                BITMAPINFO const *pbmi,
                                                UINT usage,
                                                VOID **ppvBits,
                                                HANDLE hSection,
                                                DWORD offset);
static CreateDIBSection_type TrueCreateDIBSection = nullptr;
HBITMAP WINAPI HookedCreateDIBSection(HDC hDC,
                                      BITMAPINFO const *pbmi,
                                      UINT usage,
                                      VOID **ppvBits,
                                      HANDLE hSection,
                                      DWORD offset)
{
    LOG_DEBUG("CreateDIBSection hook called");
    *ppvBits = phony_dibsection_memory.data();
    the_renderer->set_menu_source(phony_dibsection_bitmap,
                                  reinterpret_cast<char const *>(*ppvBits));
    return phony_dibsection_bitmap;
}

using GetCursorPos_type = BOOL(WINAPI *)(LPPOINT lpPoint);
static GetCursorPos_type TrueGetCursorPos = nullptr;
BOOL WINAPI HookedGetCursorPos(LPPOINT lpPoint)
{
    POINT real_pos;
    auto rv = TrueGetCursorPos(&real_pos);

    if(rv != FALSE) {
        auto conv_pos =
            the_renderer->get_cursor_pos(jkgm::make_point((int)real_pos.x, (int)real_pos.y));
        lpPoint->x = (LONG)jkgm::get<0>(conv_pos);
        lpPoint->y = (LONG)jkgm::get<1>(conv_pos);
    }

    return rv;
}

using SetDIBColorTable_type = UINT(WINAPI *)(HDC hDC,
                                             UINT iStart,
                                             UINT cEntries,
                                             RGBQUAD const *prgbq);
static SetDIBColorTable_type TrueSetDIBColorTable = nullptr;
UINT WINAPI HookedSetDIBColorTable(HDC hDC, UINT iStart, UINT cEntries, RGBQUAD const *prgbq)
{
    the_renderer->set_menu_palette(iStart, jkgm::make_span(prgbq, cEntries));
    return TrueSetDIBColorTable(hDC, iStart, cEntries, prgbq);
}

using GdiFlush_type = BOOL(WINAPI *)();
static GdiFlush_type TrueGdiFlush = nullptr;
BOOL WINAPI HookedGdiFlush()
{
    bool rv = TrueGdiFlush();
    the_renderer->present_menu_gdi();
    return rv;
}

using DeleteObject_type = BOOL(WINAPI *)(HGDIOBJ ho);
static DeleteObject_type TrueDeleteObject = nullptr;
BOOL WINAPI HookedDeleteObject(HGDIOBJ ho)
{
    if(ho == (HGDIOBJ)phony_dibsection_bitmap) {
        the_renderer->maybe_clear_menu_source(ho);
        return TRUE;
    }

    return TrueDeleteObject(ho);
}

using ChangeDisplaySettingsA_type = LONG(WINAPI *)(DEVMODEA *lpDevMode, DWORD dwFlags);
static ChangeDisplaySettingsA_type TrueChangeDisplaySettingsA = nullptr;
LONG WINAPI HookedChangeDisplaySettingsA(DEVMODEA *lpDevMode, DWORD dwFlags)
{
    LOG_DEBUG("Suppressing ChangeDisplaySettingsA");
    return DISP_CHANGE_SUCCESSFUL;
}

using ChangeDisplaySettingsW_type = LONG(WINAPI *)(DEVMODEW *lpDevMode, DWORD dwFlags);
static ChangeDisplaySettingsW_type TrueChangeDisplaySettingsW = nullptr;
LONG WINAPI HookedChangeDisplaySettingsW(DEVMODEW *lpDevMode, DWORD dwFlags)
{
    LOG_DEBUG("Called ChangeDisplaySettingsW");
    return TrueChangeDisplaySettingsW(lpDevMode, dwFlags);
}

bool attach_hooks()
{
    DetourRestoreAfterWith();
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());

    // Injected functions

    // DirectX
    TrueDirectDrawCreate =
        (DirectDrawCreate_type)DetourFindFunction("ddraw.dll", "DirectDrawCreate");
    DetourAttach(&(PVOID &)TrueDirectDrawCreate, HookedDirectDrawCreate);

    TrueDirectDrawEnumerateA =
        (DirectDrawEnumerateA_type)DetourFindFunction("ddraw.dll", "DirectDrawEnumerateA");
    DetourAttach(&(PVOID &)TrueDirectDrawEnumerateA, HookedDirectDrawEnumerateA);

    // Win32 API
    TrueCreateWindowExA = (CreateWindowExA_type)DetourFindFunction("user32.dll", "CreateWindowExA");
    DetourAttach(&(PVOID &)TrueCreateWindowExA, HookedCreateWindowExA);

    TrueGetCursorPos = (GetCursorPos_type)DetourFindFunction("user32.dll", "GetCursorPos");
    DetourAttach(&(PVOID &)TrueGetCursorPos, HookedGetCursorPos);

    TrueCreateDIBSection =
        (CreateDIBSection_type)DetourFindFunction("gdi32.dll", "CreateDIBSection");
    DetourAttach(&(PVOID &)TrueCreateDIBSection, HookedCreateDIBSection);

    TrueSetDIBColorTable =
        (SetDIBColorTable_type)DetourFindFunction("gdi32.dll", "SetDIBColorTable");
    DetourAttach(&(PVOID &)TrueSetDIBColorTable, HookedSetDIBColorTable);

    TrueGdiFlush = (GdiFlush_type)DetourFindFunction("gdi32.dll", "GdiFlush");
    DetourAttach(&(PVOID &)TrueGdiFlush, HookedGdiFlush);

    TrueDeleteObject = (DeleteObject_type)DetourFindFunction("gdi32.dll", "DeleteObject");
    DetourAttach(&(PVOID &)TrueDeleteObject, HookedDeleteObject);

    TrueChangeDisplaySettingsA =
        (ChangeDisplaySettingsA_type)DetourFindFunction("user32.dll", "ChangeDisplaySettingsA");
    DetourAttach(&(PVOID &)TrueChangeDisplaySettingsA, HookedChangeDisplaySettingsA);

    TrueChangeDisplaySettingsW =
        (ChangeDisplaySettingsW_type)DetourFindFunction("user32.dll", "ChangeDisplaySettingsW");
    DetourAttach(&(PVOID &)TrueChangeDisplaySettingsW, HookedChangeDisplaySettingsW);

    LONG error = DetourTransactionCommit();
    return error == NO_ERROR;
}

bool detach_hooks()
{
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());

    // Detach injected functions
    DetourDetach(&(PVOID &)TrueDirectDrawCreate, HookedDirectDrawCreate);
    DetourDetach(&(PVOID &)TrueDirectDrawEnumerateA, HookedDirectDrawEnumerateA);
    DetourDetach(&(PVOID &)TrueCreateWindowExA, HookedCreateWindowExA);
    DetourDetach(&(PVOID &)TrueGetCursorPos, HookedGetCursorPos);
    DetourDetach(&(PVOID &)TrueCreateDIBSection, HookedCreateDIBSection);
    DetourDetach(&(PVOID &)TrueSetDIBColorTable, HookedSetDIBColorTable);
    DetourDetach(&(PVOID &)TrueGdiFlush, HookedGdiFlush);
    DetourDetach(&(PVOID &)TrueDeleteObject, HookedDeleteObject);
    DetourDetach(&(PVOID &)TrueChangeDisplaySettingsA, HookedChangeDisplaySettingsA);
    DetourDetach(&(PVOID &)TrueChangeDisplaySettingsW, HookedChangeDisplaySettingsW);

    LONG error = DetourTransactionCommit();
    return error == NO_ERROR;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved)
{
    if(DetourIsHelperProcess()) {
        return TRUE;
    }

    if(ul_reason_for_call == DLL_PROCESS_ATTACH) {
        jkgm::setup_default_logging();
        the_config = jkgm::load_config_file();

        if(the_config->log_path.has_value()) {
            jkgm::add_file_logging(*the_config->log_path);
        }

        active_profile = detect_game_profile();

        // FOV is an engine setting and applies to both renderers.
        configure_mots_fov();

        if(mots_fov_rollback_failed) {
            LOG_ERROR(
                "Aborting startup after MotS FOV rollback failure");

            return FALSE;
        }

        if(active_profile) {
            if(!attach_profile_hooks()) {
                LOG_ERROR("Failed to attach game display profile hooks");
                return FALSE;
            }

            profile_hooks_attached = true;

            if(active_profile == &mots_profile) {
                if(!lock_mots_acceleration()) {
                    LOG_ERROR("Failed to lock MotS acceleration settings");
                    detach_profile_hooks();
                    profile_hooks_attached = false;
                    return FALSE;
                }

                LOG_DEBUG("MotS acceleration checkbox locked");

                checkbox_appearance_attached =
                    attach_checkbox_appearance();

                if(checkbox_appearance_attached) {
                    LOG_DEBUG("MotS disabled checkbox appearance attached");
                }
                else {
                    LOG_DEBUG("MotS disabled checkbox appearance unavailable");
                }
            }

            if(active_profile == &mots_profile) {
                if(the_config->jkgfxmod) {
                    LOG_DEBUG("MotS detected: hardware display profile");
                }
                else {
                    LOG_DEBUG("MotS detected: software display profile");
                }
            }
            else {
                if(the_config->jkgfxmod) {
                    LOG_DEBUG("JK detected: hardware display profile");
                }
                else {
                    LOG_DEBUG("JK detected: software display profile");
                }
            }
        }
        else {
            LOG_DEBUG("Automatic game display profile not applicable");
        }

        if(!the_config->jkgfxmod) {
            if(active_profile == &mots_profile &&
               has_windowgui_argument()) {

                if(install_mots_windowed_selection()) {
                    LOG_DEBUG("MotS windowed selection patch installed");
                }
                else {
                    LOG_ERROR("MotS windowed selection patch unavailable");
                }
            }

            LOG_DEBUG("JkGfxMod disabled; using original renderer");
            return TRUE;
        }

        // Select the renderer display mode from the game command line.
        // Fullscreen is no longer a configurable JSON option.
        the_config->fullscreen = !has_windowgui_argument();

        if(!the_config->fullscreen) {
            if(the_config->windowed_resolution.has_value()) {
                the_config->resolution =
                    *the_config->windowed_resolution;
            }

            if(the_config->windowed_hud_scale.has_value()) {
                the_config->hud_scale =
                    *the_config->windowed_hud_scale;
            }
        }

        LOG_DEBUG(
            "JkGfxMod display mode: ",
            the_config->fullscreen ? "fullscreen" : "windowed");

        LOG_DEBUG(
            "JkGfxMod output resolution: ",
            std::get<0>(the_config->resolution),
            "x",
            std::get<1>(the_config->resolution));

        LOG_DEBUG(
            "JkGfxMod HUD scale: ",
            std::to_string(the_config->hud_scale));

        the_renderer = jkgm::create_renderer(hModule, the_config.get());

        LOG_DEBUG("Attaching renderer to process");

        if(!attach_hooks()) {
            LOG_ERROR("Failed to commit Detours hook transaction");
            jkgm::report_error_message(
                "Critical failure: JkGfxMod failed to attach to this application");
            return FALSE;
        }

        renderer_hooks_attached = true;

        LOG_DEBUG("Finished attaching renderer to process");
    }
    else if(ul_reason_for_call == DLL_PROCESS_DETACH) {
        if(lpReserved == nullptr) {
            uninstall_mots_fov();

            if(mots_fov_rollback_failed) {
                LOG_ERROR(
                    "Fatal MotS FOV rollback failure during detach");

                TerminateProcess(
                    GetCurrentProcess(), ERROR_DLL_INIT_FAILED);
            }

            uninstall_mots_windowed_selection();
            detach_checkbox_appearance();
            unlock_mots_acceleration();

            if(profile_hooks_attached) {
                detach_profile_hooks();
            }
        }

        if(!renderer_hooks_attached) {
            return TRUE;
        }

        if(lpReserved != nullptr) {
            // The process is terminating. Avoid destroying OpenGL
            // resources under the loader lock after window teardown.
            // Windows will reclaim process-owned resources.
            the_renderer.release();
        }
        else {
            detach_hooks();
        }
    }

    return TRUE;
}
