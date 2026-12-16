#include "base/default_logger.hpp"
#include "base/log.hpp"
#include "base/span.hpp"
#include "common/config.hpp"
#include "common/error_reporter.hpp"
#include "renderer.hpp"
#include "dxguids.hpp"
#include <cstring>
#include <Windows.h>
#include <cwchar>
#include <string>
#include <detours/detours.h>

static std::unique_ptr<jkgm::renderer> the_renderer;
static std::unique_ptr<jkgm::config> the_config;
static bool renderer_hooks_attached = false;
static bool profile_hooks_attached = false;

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
        matches_code(0x0041708C, display_guid_call,
                     sizeof(display_guid_call)) &&
        matches_code(0x004170A6, device_guid_call,
                     sizeof(device_guid_call)) &&
        matches_code(0x004170C0, display_mode_call,
                     sizeof(display_mode_call)) &&
        matches_code(0x004170D9, acceleration_call,
                     sizeof(acceleration_call)) &&
        matches_code(0x005872D0, device_name,
                     sizeof(device_name)) &&
        matches_code(0x005872EC, accel_name,
                     sizeof(accel_name));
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
           0x00417757, acceleration_ui_original,
           sizeof(acceleration_ui_original)) ||
       !matches_code(
           0x00417900, acceleration_callback_original,
           sizeof(acceleration_callback_original))) {
        return false;
    }

    if(!write_mots_code(
           0x00417757, acceleration_ui_locked,
           sizeof(acceleration_ui_locked))) {
        write_mots_code(
            0x00417757, acceleration_ui_original,
            sizeof(acceleration_ui_original));
        return false;
    }

    if(!write_mots_code(
           0x00417900, acceleration_callback_locked,
           sizeof(acceleration_callback_locked))) {
        write_mots_code(
            0x00417900, acceleration_callback_original,
            sizeof(acceleration_callback_original));

        write_mots_code(
            0x00417757, acceleration_ui_original,
            sizeof(acceleration_ui_original));

        return false;
    }

    // Preserve visibility while disabling menu interaction.
    if(!matches_code(
           0x00586064, acceleration_interactive,
           sizeof(acceleration_interactive)) ||
       !write_mots_code(
           0x00586064, acceleration_noninteractive,
           sizeof(acceleration_noninteractive))) {

        write_mots_code(
            0x00417757, acceleration_ui_original,
            sizeof(acceleration_ui_original));

        write_mots_code(
            0x00417900, acceleration_callback_original,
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
        0x00417757, acceleration_ui_original,
        sizeof(acceleration_ui_original));

    write_mots_code(
        0x00417900, acceleration_callback_original,
        sizeof(acceleration_callback_original));

    write_mots_code(
        0x00586064, acceleration_interactive,
        sizeof(acceleration_interactive));

    acceleration_locked = false;
}

static bool attach_profile_hooks()
{
    TrueReadBinary =
        reinterpret_cast<ReadBinary_type>(0x00561D10);
    TrueReadInteger =
        reinterpret_cast<ReadInteger_type>(0x00561AD0);
    TrueReadBoolean =
        reinterpret_cast<ReadBoolean_type>(0x00561C30);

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

        if(is_supported_mots()) {
            if(!attach_profile_hooks()) {
                LOG_ERROR("Failed to attach MotS display profile hooks");
                return FALSE;
            }

            profile_hooks_attached = true;

            if(!lock_mots_acceleration()) {
                LOG_ERROR("Failed to lock MotS acceleration settings");
                detach_profile_hooks();
                profile_hooks_attached = false;
                return FALSE;
            }

            LOG_DEBUG("MotS acceleration checkbox locked");

            if(the_config->jkgfxmod) {
                LOG_DEBUG("MotS detected: hardware display profile");
            }
            else {
                LOG_DEBUG("MotS detected: software display profile");
            }
        }
        else {
            LOG_DEBUG("Automatic MotS display profile not applicable");
        }

        if(!the_config->jkgfxmod) {

            LOG_DEBUG("JkGfxMod disabled; using original renderer");
            return TRUE;
        }

        // Keep renderer display mode synchronized with the game.
        // Override the in-memory configuration without modifying JSON.
        the_config->fullscreen = !has_windowgui_argument();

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
