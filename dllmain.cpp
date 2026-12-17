#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <shellapi.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <new>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "MinHook.h"
#include "kiero.h"
#include "imgui.h"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx12.h"

#pragma warning(push)
#pragma warning(disable : 4005 4309 4369)
#include "SDK/Basic.hpp"
#include "SDK/CoreUObject_classes.hpp"
#include "SDK/Engine_classes.hpp"
#include "SDK/AkAudio_classes.hpp"
#include "SDK/Polaris_classes.hpp"
#pragma warning(pop)

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "winhttp.lib")

// ------------------------- Mod Metadata -------------------------

static constexpr const char* kModName = "Tekken 8 Welcome Announcer";
static constexpr const char* kModVersion = "1.0.1"; // Update this for each release
static constexpr bool kIsTestBuild = false;          // Set to true for internal test builds, false for public release
static constexpr const char* kDefaultUpdateApiUrl = "https://api.github.com/repos/corkgp/TK8-WelcomeAnnouncer-ASI/releases/latest";
static constexpr const char* kDefaultReleasePageUrl = "https://github.com/corkgp/TK8-WelcomeAnnouncer-ASI/releases/latest";
static constexpr const char* kReleaseAssetName = "TekkenWelcomeAnnouncer.asi";
static constexpr const char* kBackupPrefix = "TekkenWelcomeAnnouncer";

static constexpr const char* kDefaultLabel1 = "Audio 1 (1034863535.wem)";
static constexpr const char* kDefaultLabel2 = "Audio 2 (877882997.wem)";
static constexpr size_t kLabelBufSize = 128;

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

// ------------------------- Keybinds, Configuration & Auto-INI -------------------------

enum class AudioChoice : int {
    Koift = 0,  // Play_vo_sys_054_welcomettkoift (1034863535.wem)
    Koift8 = 1, // Play_vo_sys_055_welcomettkoift8 (877882997.wem)
    Random = 2  // Random (50/50) between Audio 1 and Audio 2
};

enum ModFlags : uint32_t {
    MOD_NONE = 0,
    MOD_LCTRL = 1u << 0,
    MOD_RCTRL = 1u << 1,
    MOD_LSHIFT = 1u << 2,
    MOD_RSHIFT = 1u << 3,
    MOD_LALT = 1u << 4,
    MOD_RALT = 1u << 5
};

enum class BadgeAnchor : int {
    BottomLeft = 0,
    BottomRight = 1,
    TopLeft = 2,
    TopRight = 3,
    Custom = 4
};

enum class StatusToastAnchor : int {
    SameAsStartupBadge = 0,
    BottomLeft = 1,
    BottomRight = 2,
    TopLeft = 3,
    TopRight = 4,
    Custom = 5
};

struct KeyBind {
    int vk = 0;
    uint32_t mods = MOD_NONE;

    bool operator==(const KeyBind& o) const { return vk == o.vk && mods == o.mods; }
    bool operator!=(const KeyBind& o) const { return !(*this == o); }
};

enum class RebindTarget : int {
    None = 0,
    ToggleModKey = 1,
    MenuKey = 2,
    CycleAudioKey = 3
};

struct AnnouncerConfig {
    // Shortcuts (defaults: F1 Toggle Mod, L-Ctrl + F1 Menu, L-Shift + F1 Cycle Audio)
    KeyBind toggleModBind{ VK_F1, MOD_NONE };
    KeyBind menuBind{ VK_F1, MOD_LCTRL };
    KeyBind cycleAudioBind{ VK_F1, MOD_LSHIFT };
    bool keybindsConfigured = false;
    bool enableToggleKeybind = true;
    bool enableCycleAudioKeybind = true;
    bool enableOnLaunch = true;

    // Announcer audio & playback options
    AudioChoice audioChoice = AudioChoice::Random;
    bool stopPreviousOnRetrigger = true;
    bool replayOnStageSelectBackout = false;
    bool replayOnSideSelectBackout = true;
    bool replayOnReturnFromMatch = true;

    std::string labelAudio1 = kDefaultLabel1;
    std::string labelAudio2 = kDefaultLabel2;

    // Startup confirmation badge
    bool showStartupBadge = true;
    int startupBadgeSeconds = 5;
    int badgeAnchor = static_cast<int>(BadgeAnchor::BottomLeft);
    int badgeCustomX = -1;
    int badgeCustomY = -1;

    // Enable/Disable status notification overlay
    bool showStatusToast = true;
    int statusToastSeconds = 3;
    int statusToastAnchor = static_cast<int>(StatusToastAnchor::SameAsStartupBadge);
    int statusToastCustomX = -1;
    int statusToastCustomY = -1;

    // In-game update checker
    bool checkForUpdatesOnLaunch = true;
    bool keepOldBackups = true;
    std::string customUpdateUrl; // Optional [Updates] UpdateUrl= override (honored only when kIsTestBuild == true)
};

static std::wstring g_modulePathW;
static std::wstring g_iniPathW;
static std::mutex g_cfgMutex;
static std::mutex g_diskWriteMutex;
static std::mutex g_rebindMutex;
static AnnouncerConfig g_cfg;

static std::atomic<bool> g_shuttingDown{ false };

// ProcessEvent heartbeat & self-healing hook recovery state
static std::atomic<void*> g_peHookAddr{ nullptr };
static std::atomic<bool> g_peIsHost{ false };
static std::atomic<bool> g_peGameThreadSeen{ false };
static std::atomic<bool> g_peRecoverRunning{ false };

static void TriggerProcessEventRecoveryAsync();

static std::atomic<bool> g_modEnabled{ true };
static HANDLE g_configSaveEvent = nullptr;
static std::atomic<bool> g_configDirty{ false };
static std::atomic<bool> g_menuOpen{ false };
static std::atomic<bool> g_firstTimeSetupOpen{ false };
static std::atomic<int> g_rebindTarget{ static_cast<int>(RebindTarget::None) };
static std::atomic<DWORD> g_gameThreadId{ 0 };
static std::atomic<HWND> g_unrealHwnd{ nullptr };
static std::atomic<uint64_t> g_statusToastSeq{ 0 };
static std::atomic<bool> g_showStartupBadgeFast{ true };
static std::atomic<uint64_t> g_cfgVersion{ 1 };
static std::atomic<uint64_t> g_menuBindPacked{ 0 };
static std::atomic<uint64_t> g_toggleBindPacked{ 0 };
static std::atomic<bool> g_enableToggleKeybindFast{ true };
static std::atomic<uint64_t> g_cycleAudioBindPacked{ 0 };
static std::atomic<bool> g_enableCycleAudioKeybindFast{ true };

static inline uint64_t PackKeyBind(const KeyBind& kb) {
    return static_cast<uint64_t>(static_cast<uint32_t>(kb.vk)) |
        (static_cast<uint64_t>(kb.mods) << 32);
}

static inline int UnpackKeyBindVk(uint64_t packed) {
    return static_cast<int>(static_cast<uint32_t>(packed & 0xFFFFFFFFULL));
}

static inline uint32_t UnpackKeyBindMods(uint64_t packed) {
    return static_cast<uint32_t>(packed >> 32);
}

static void SyncFastConfigAtomicsLocked(const AnnouncerConfig& cfg) {
    g_showStartupBadgeFast.store(cfg.showStartupBadge, std::memory_order_relaxed);
    g_menuBindPacked.store(PackKeyBind(cfg.menuBind), std::memory_order_relaxed);
    g_toggleBindPacked.store(PackKeyBind(cfg.toggleModBind), std::memory_order_relaxed);
    g_enableToggleKeybindFast.store(cfg.enableToggleKeybind, std::memory_order_relaxed);
    g_cycleAudioBindPacked.store(PackKeyBind(cfg.cycleAudioBind), std::memory_order_relaxed);
    g_enableCycleAudioKeybindFast.store(cfg.enableCycleAudioKeybind, std::memory_order_relaxed);
    g_cfgVersion.fetch_add(1, std::memory_order_release);
}

static AnnouncerConfig GetConfigSnapshot() {
    std::lock_guard<std::mutex> lock(g_cfgMutex);
    return g_cfg;
}

static void SetModEnabledState(bool nextEnabled) {
    g_modEnabled.store(nextEnabled, std::memory_order_release);
    g_statusToastSeq.fetch_add(1, std::memory_order_release);
}

// Cross-ASI coordination handles (badge/toast stacking, setup cascade, rebind lock)
static ULONGLONG g_badgeStartTick = 0;
static bool g_badgeExpired = false;
static HANDLE g_badgeSlotHandle = nullptr;
static int g_badgeSlotIndex = -1;
static int g_badgeSlotCorner = -1;

static uint64_t g_lastHandledToastSeq = 0;
static ULONGLONG g_toastStartTick = 0;
static bool g_toastActive = false;
static HANDLE g_toastSlotHandle = nullptr;
static int g_toastSlotIndex = -1;
static int g_toastSlotCorner = -1;

static HANDLE g_setupSlotHandle = nullptr;
static int g_setupSlotIndex = -1;
static HANDLE g_updateSlotHandle = nullptr;
static int g_updateSlotIndex = -1;
static HANDLE g_rebindLockHandle = nullptr;

static bool g_wasMenuOpen = false;
static bool g_wasSetupOpen = false;
static bool g_wasUpdatePopupOpen = false;
static bool g_applyBadgeCustomPosOnce = true;
static bool g_badgePosDirty = false;
static bool g_applyToastCustomPosOnce = true;
static bool g_toastPosDirty = false;

static void ReleaseSlotHandle(HANDLE& handle, int& slotIndex, int& slotCorner) {
    if (handle) {
        CloseHandle(handle);
        handle = nullptr;
    }
    slotIndex = -1;
    slotCorner = -1;
}

static int AcquireSlotHandle(int corner, HANDLE& handle, int& slotIndex, int& slotCorner) {
    if (handle && slotCorner == corner && slotIndex >= 0) {
        return slotIndex;
    }
    ReleaseSlotHandle(handle, slotIndex, slotCorner);

    const DWORD pid = GetCurrentProcessId();
    for (int slot = 0; slot < 16; ++slot) {
        wchar_t evName[128]{};
        std::swprintf(evName, sizeof(evName) / sizeof(evName[0]),
            L"Local\\TK8_ASI_BadgeSlot_%lu_%d_%d", pid, corner, slot);

        SetLastError(0);
        HANDLE h = CreateEventW(nullptr, TRUE, FALSE, evName);
        if (h) {
            if (GetLastError() != ERROR_ALREADY_EXISTS) {
                handle = h;
                slotIndex = slot;
                slotCorner = corner;
                return slot;
            }
            CloseHandle(h);
        }
    }

    slotIndex = 0;
    slotCorner = corner;
    return 0;
}

static void ReleaseBadgeSlot() { ReleaseSlotHandle(g_badgeSlotHandle, g_badgeSlotIndex, g_badgeSlotCorner); }
static int AcquireBadgeSlot(int corner) { return AcquireSlotHandle(corner, g_badgeSlotHandle, g_badgeSlotIndex, g_badgeSlotCorner); }
static void ReleaseToastSlot() { ReleaseSlotHandle(g_toastSlotHandle, g_toastSlotIndex, g_toastSlotCorner); }
static int AcquireToastSlot(int corner) { return AcquireSlotHandle(corner, g_toastSlotHandle, g_toastSlotIndex, g_toastSlotCorner); }

static void ReleaseNamedSlot(HANDLE& handle, int& slotIndex) {
    if (handle) {
        CloseHandle(handle);
        handle = nullptr;
    }
    slotIndex = -1;
}

static int AcquireNamedSlot(const wchar_t* prefix, HANDLE& handle, int& slotIndex) {
    if (handle && slotIndex >= 0) {
        return slotIndex;
    }
    const DWORD pid = GetCurrentProcessId();
    for (int slot = 0; slot < 16; ++slot) {
        wchar_t evName[128]{};
        std::swprintf(evName, sizeof(evName) / sizeof(evName[0]),
            L"Local\\TK8_ASI_%ls_%lu_%d", prefix, pid, slot);

        SetLastError(0);
        HANDLE h = CreateEventW(nullptr, TRUE, FALSE, evName);
        if (h) {
            if (GetLastError() != ERROR_ALREADY_EXISTS) {
                handle = h;
                slotIndex = slot;
                return slot;
            }
            CloseHandle(h);
        }
    }
    slotIndex = 0;
    return 0;
}

static void ReleaseSetupSlot() { ReleaseNamedSlot(g_setupSlotHandle, g_setupSlotIndex); }
static int AcquireSetupSlot() { return AcquireNamedSlot(L"SetupSlot", g_setupSlotHandle, g_setupSlotIndex); }
static void ReleaseUpdateSlot() { ReleaseNamedSlot(g_updateSlotHandle, g_updateSlotIndex); }
static int AcquireUpdateSlot() { return AcquireNamedSlot(L"UpdateSlot", g_updateSlotHandle, g_updateSlotIndex); }

static std::string ToLowerAscii(std::string s) {
    for (char& c : s) {
        if (static_cast<unsigned char>(c) < 0x80) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
    }
    return s;
}

static void SetRebindTarget(RebindTarget target) {
    std::lock_guard<std::mutex> lock(g_rebindMutex);
    if (target != RebindTarget::None) {
        if (!g_rebindLockHandle) {
            wchar_t evName[96]{};
            std::swprintf(evName, sizeof(evName) / sizeof(evName[0]),
                L"Local\\TK8_ASI_Rebinding_%lu", GetCurrentProcessId());
            SetLastError(0);
            HANDLE h = CreateEventW(nullptr, TRUE, FALSE, evName);
            if (h) {
                if (GetLastError() == ERROR_ALREADY_EXISTS) {
                    // Another ASI mod is currently rebinding; do not double-bind simultaneously
                    CloseHandle(h);
                    return;
                }
                g_rebindLockHandle = h;
            }
        }
        g_rebindTarget.store(static_cast<int>(target), std::memory_order_release);
    }
    else {
        g_rebindTarget.store(static_cast<int>(RebindTarget::None), std::memory_order_release);
        if (g_rebindLockHandle) {
            CloseHandle(g_rebindLockHandle);
            g_rebindLockHandle = nullptr;
        }
    }
}

static bool IsAnotherModRebinding() {
    {
        std::lock_guard<std::mutex> lock(g_rebindMutex);
        if (g_rebindLockHandle) return false;
    }
    wchar_t evName[96]{};
    std::swprintf(evName, sizeof(evName) / sizeof(evName[0]),
        L"Local\\TK8_ASI_Rebinding_%lu", GetCurrentProcessId());
    HANDLE h = OpenEventW(SYNCHRONIZE, FALSE, evName);
    if (h) {
        CloseHandle(h);
        return true;
    }
    return false;
}

static bool IsModifierKey(WPARAM vk) {
    return vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL ||
        vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT ||
        vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU;
}

static uint32_t GetCurrentModifiers(bool useMessageQueueState = false) {
    auto isDown = [useMessageQueueState](int vk) -> bool {
        return ((useMessageQueueState ? GetKeyState(vk) : GetAsyncKeyState(vk)) & 0x8000) != 0;
        };
    uint32_t m = MOD_NONE;
    if (isDown(VK_LCONTROL)) m |= MOD_LCTRL;
    if (isDown(VK_RCONTROL)) m |= MOD_RCTRL;
    if (isDown(VK_LSHIFT))   m |= MOD_LSHIFT;
    if (isDown(VK_RSHIFT))   m |= MOD_RSHIFT;
    if (isDown(VK_LMENU))    m |= MOD_LALT;
    if (isDown(VK_RMENU))    m |= MOD_RALT;
    return m;
}

static std::string GetKeyName(int vk) {
    UINT sc = MapVirtualKeyA(static_cast<UINT>(vk), MAPVK_VK_TO_VSC);
    switch (vk) {
    case VK_INSERT: case VK_DELETE: case VK_HOME: case VK_END:
    case VK_PRIOR: case VK_NEXT: case VK_LEFT: case VK_RIGHT:
    case VK_UP: case VK_DOWN: case VK_DIVIDE: case VK_NUMLOCK:
        sc |= 0x100;
        break;
    default:
        break;
    }
    char name[64]{};
    if (GetKeyNameTextA(static_cast<LONG>(sc << 16), name, sizeof(name)) > 0) {
        return std::string(name);
    }
    char fallback[16]{};
    std::snprintf(fallback, sizeof(fallback), "VK_%02X", vk);
    return std::string(fallback);
}

static std::string FormatModifiers(uint32_t mods) {
    std::string s;
    if (mods & MOD_LCTRL)  s += "L-Ctrl + ";
    if (mods & MOD_RCTRL)  s += "R-Ctrl + ";
    if (mods & MOD_LSHIFT) s += "L-Shift + ";
    if (mods & MOD_RSHIFT) s += "R-Shift + ";
    if (mods & MOD_LALT)   s += "L-Alt + ";
    if (mods & MOD_RALT)   s += "R-Alt + ";
    return s;
}

static std::string FormatKeyBind(const KeyBind& kb) {
    return FormatModifiers(kb.mods) + GetKeyName(kb.vk);
}

static std::string TrimWhitespace(const char* s) {
    if (!s) return {};
    const char* start = s;
    while (*start == ' ' || *start == '\t' || *start == '\r' || *start == '\n') ++start;
    const char* end = start + std::strlen(start);
    while (end > start && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '\n')) --end;
    return std::string(start, static_cast<size_t>(end - start));
}

static std::string BuildAnnouncerStatusText(const AnnouncerConfig& cfg, bool enabled) {
    std::string audioLabel;
    switch (cfg.audioChoice) {
    case AudioChoice::Koift:
        audioLabel = cfg.labelAudio1.empty() ? std::string(kDefaultLabel1) : cfg.labelAudio1;
        break;
    case AudioChoice::Koift8:
        audioLabel = cfg.labelAudio2.empty() ? std::string(kDefaultLabel2) : cfg.labelAudio2;
        break;
    case AudioChoice::Random:
    default:
        audioLabel = "Random (50/50)";
        break;
    }
    return (enabled ? "ENABLED | " : "DISABLED | ") + audioLabel;
}

static std::wstring Utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) return {};
    const int needed = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), out.data(), needed);
    return out;
}

static std::string WideToUtf8(const wchar_t* wstr) {
    if (!wstr || wstr[0] == L'\0') return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) return {};
    std::string out(static_cast<size_t>(needed - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wstr, -1, out.data(), needed, nullptr, nullptr);
    return out;
}

static bool IsHttpOrHttpsUrl(const std::string& url, bool allowHttp = true) {
    if (url.size() < 8) return false;
    for (unsigned char c : url) {
        if (c <= 0x20 || c == 0x7F) return false;
    }
    const std::string lower = ToLowerAscii(url.substr(0, 8));
    size_t hostStart = 0;
    if (lower.rfind("https://", 0) == 0) {
        hostStart = 8;
    }
    else if (allowHttp && lower.rfind("http://", 0) == 0) {
        hostStart = 7;
    }
    else {
        return false;
    }
    return url.size() > hostStart && url[hostStart] != '/';
}

static void InitIniPath(HMODULE mod) {
    std::wstring wpath(MAX_PATH, L'\0');
    for (;;) {
        const DWORD len = GetModuleFileNameW(mod, wpath.data(), static_cast<DWORD>(wpath.size()));
        if (len == 0) {
            g_modulePathW.clear();
            g_iniPathW.clear();
            return;
        }
        if (len < wpath.size() - 1) {
            wpath.resize(len);
            break;
        }
        if (wpath.size() >= 32768) {
            wpath.resize(len);
            break;
        }
        wpath.resize(wpath.size() * 2);
    }
    g_modulePathW = wpath;
    std::wstring wbase = wpath;
    const size_t wdot = wbase.find_last_of(L'.');
    const size_t wslash = wbase.find_last_of(L"\\/");
    if (wdot != std::wstring::npos && (wslash == std::wstring::npos || wdot > wslash)) {
        wbase.resize(wdot);
    }
    g_iniPathW = wbase + L".ini";
}

static void LoadConfig() {
    if (g_iniPathW.empty()) return;
    const wchar_t* p = g_iniPathW.c_str();
    std::lock_guard<std::mutex> lock(g_cfgMutex);

    const int cfgFlag = static_cast<int>(GetPrivateProfileIntW(L"Settings", L"KeybindsConfigured", -1, p));
    const int savedToggleKey = static_cast<int>(GetPrivateProfileIntW(L"Settings", L"ToggleModKey", -1, p));
    const uint32_t savedToggleMods = static_cast<uint32_t>(GetPrivateProfileIntW(L"Settings", L"ToggleModMods", 0, p));
    const int savedMenuKey = static_cast<int>(GetPrivateProfileIntW(L"Settings", L"MenuKey", -1, p));
    const int savedCycleKey = static_cast<int>(GetPrivateProfileIntW(L"Settings", L"CycleAudioKey", -1, p));
    const int legacyMenuVk = static_cast<int>(GetPrivateProfileIntW(L"Keybinds", L"ToggleMenuVK", -1, p));

    if (cfgFlag == 1) {
        g_cfg.keybindsConfigured = true;
    }
    else if (cfgFlag == 0) {
        g_cfg.keybindsConfigured = false;
    }
    else {
        g_cfg.keybindsConfigured = (savedToggleKey != -1 && savedMenuKey != -1) || (legacyMenuVk != -1);
    }

    g_cfg.toggleModBind.vk = (savedToggleKey != -1) ? savedToggleKey : VK_F1;
    g_cfg.toggleModBind.mods = (savedToggleKey != -1) ? savedToggleMods : MOD_NONE;

    if (savedMenuKey != -1) {
        g_cfg.menuBind.vk = savedMenuKey;
        g_cfg.menuBind.mods = static_cast<uint32_t>(GetPrivateProfileIntW(L"Settings", L"MenuMods", 0, p));
    }
    else if (legacyMenuVk != -1) {
        g_cfg.menuBind.vk = legacyMenuVk;
        uint32_t mods = MOD_NONE;
        if (GetPrivateProfileIntW(L"Keybinds", L"ToggleMenuLCtrl", 1, p) != 0) mods |= MOD_LCTRL;
        if (GetPrivateProfileIntW(L"Keybinds", L"ToggleMenuRCtrl", 0, p) != 0) mods |= MOD_RCTRL;
        if (GetPrivateProfileIntW(L"Keybinds", L"ToggleMenuLShift", 0, p) != 0) mods |= MOD_LSHIFT;
        if (GetPrivateProfileIntW(L"Keybinds", L"ToggleMenuRShift", 0, p) != 0) mods |= MOD_RSHIFT;
        if (GetPrivateProfileIntW(L"Keybinds", L"ToggleMenuLAlt", 0, p) != 0) mods |= MOD_LALT;
        if (GetPrivateProfileIntW(L"Keybinds", L"ToggleMenuRAlt", 0, p) != 0) mods |= MOD_RALT;
        g_cfg.menuBind.mods = mods;
    }
    else {
        g_cfg.menuBind = { VK_F1, MOD_LCTRL };
    }

    g_cfg.cycleAudioBind.vk = (savedCycleKey != -1) ? savedCycleKey : VK_F1;
    g_cfg.cycleAudioBind.mods = static_cast<uint32_t>(
        GetPrivateProfileIntW(L"Settings", L"CycleAudioMods", (savedCycleKey == -1) ? static_cast<int>(MOD_LSHIFT) : 0, p)
        );
    g_cfg.enableToggleKeybind = GetPrivateProfileIntW(L"Settings", L"EnableToggleKeybind", 1, p) != 0;
    g_cfg.enableCycleAudioKeybind = GetPrivateProfileIntW(L"Settings", L"EnableCycleAudioKeybind", 1, p) != 0;

    auto readIntWithLegacy = [p](const wchar_t* key, int defVal) -> int {
        const int legacyVal = static_cast<int>(GetPrivateProfileIntW(L"General", key, defVal, p));
        return static_cast<int>(GetPrivateProfileIntW(L"Settings", key, legacyVal, p));
        };

    g_cfg.enableOnLaunch = readIntWithLegacy(L"EnableOnLaunch", 1) != 0;
    const int choice = readIntWithLegacy(L"AudioChoice", static_cast<int>(AudioChoice::Random));
    g_cfg.audioChoice = static_cast<AudioChoice>(std::clamp(choice, 0, 2));
    g_cfg.stopPreviousOnRetrigger = readIntWithLegacy(L"StopPreviousOnRetrigger", 1) != 0;


    g_cfg.replayOnStageSelectBackout = readIntWithLegacy(L"ReplayOnStageSelectBackout", 0) != 0;
    g_cfg.replayOnSideSelectBackout = readIntWithLegacy(L"ReplayOnSideSelectBackout", 1) != 0;
    g_cfg.replayOnReturnFromMatch = readIntWithLegacy(L"ReplayOnReturnFromMatch", 1) != 0;

    wchar_t labelBuf[kLabelBufSize]{};
    GetPrivateProfileStringW(L"Labels", L"Audio1", Utf8ToWide(kDefaultLabel1).c_str(), labelBuf, static_cast<DWORD>(kLabelBufSize), p);
    const std::string loadedLabel1 = WideToUtf8(labelBuf);
    g_cfg.labelAudio1 = loadedLabel1.empty() ? std::string(kDefaultLabel1) : loadedLabel1;

    GetPrivateProfileStringW(L"Labels", L"Audio2", Utf8ToWide(kDefaultLabel2).c_str(), labelBuf, static_cast<DWORD>(kLabelBufSize), p);
    const std::string loadedLabel2 = WideToUtf8(labelBuf);
    g_cfg.labelAudio2 = loadedLabel2.empty() ? std::string(kDefaultLabel2) : loadedLabel2;

    g_cfg.showStartupBadge = GetPrivateProfileIntW(L"Settings", L"ShowStartupBadge", 1, p) != 0;
    g_cfg.startupBadgeSeconds = static_cast<int>(GetPrivateProfileIntW(L"Settings", L"StartupBadgeSeconds", 5, p));
    g_cfg.badgeAnchor = static_cast<int>(GetPrivateProfileIntW(L"Settings", L"BadgeAnchor", static_cast<int>(BadgeAnchor::BottomLeft), p));
    g_cfg.badgeCustomX = static_cast<int>(GetPrivateProfileIntW(L"Settings", L"BadgePosX", -1, p));
    g_cfg.badgeCustomY = static_cast<int>(GetPrivateProfileIntW(L"Settings", L"BadgePosY", -1, p));

    g_cfg.showStatusToast = GetPrivateProfileIntW(L"Settings", L"ShowStatusToast", 1, p) != 0;
    g_cfg.statusToastSeconds = static_cast<int>(GetPrivateProfileIntW(L"Settings", L"StatusToastSeconds", 3, p));
    g_cfg.statusToastAnchor = static_cast<int>(GetPrivateProfileIntW(L"Settings", L"StatusToastAnchor", static_cast<int>(StatusToastAnchor::SameAsStartupBadge), p));
    g_cfg.statusToastCustomX = static_cast<int>(GetPrivateProfileIntW(L"Settings", L"StatusToastPosX", -1, p));
    g_cfg.statusToastCustomY = static_cast<int>(GetPrivateProfileIntW(L"Settings", L"StatusToastPosY", -1, p));

    g_cfg.checkForUpdatesOnLaunch = GetPrivateProfileIntW(L"Settings", L"CheckForUpdatesOnLaunch", 1, p) != 0;
    g_cfg.keepOldBackups = GetPrivateProfileIntW(L"Settings", L"KeepOldBackups", 1, p) != 0;
    wchar_t customUrlBuf[512]{};
    GetPrivateProfileStringW(L"Updates", L"UpdateUrl", L"", customUrlBuf, static_cast<DWORD>(sizeof(customUrlBuf) / sizeof(customUrlBuf[0])), p);
    g_cfg.customUpdateUrl = TrimWhitespace(WideToUtf8(customUrlBuf).c_str());

    g_cfg.startupBadgeSeconds = std::clamp(g_cfg.startupBadgeSeconds, 1, 15);
    if (g_cfg.badgeAnchor < 0 || g_cfg.badgeAnchor > static_cast<int>(BadgeAnchor::Custom)) {
        g_cfg.badgeAnchor = static_cast<int>(BadgeAnchor::BottomLeft);
    }
    g_cfg.statusToastSeconds = std::clamp(g_cfg.statusToastSeconds, 1, 15);
    if (g_cfg.statusToastAnchor < 0 || g_cfg.statusToastAnchor > static_cast<int>(StatusToastAnchor::Custom)) {
        g_cfg.statusToastAnchor = static_cast<int>(StatusToastAnchor::SameAsStartupBadge);
    }

    g_modEnabled.store(g_cfg.enableOnLaunch, std::memory_order_relaxed);
    g_firstTimeSetupOpen.store(!g_cfg.keybindsConfigured, std::memory_order_relaxed);
    SyncFastConfigAtomicsLocked(g_cfg);
}

static bool AtomicWriteUtf16Ini(const std::wstring& path, const std::wstring& body) {
    const std::wstring tmpPath = path + L".tmp";
    HANDLE hFile = CreateFileW(
        tmpPath.c_str(),
        GENERIC_WRITE,
        0,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    );
    if (hFile == INVALID_HANDLE_VALUE) return false;

    const wchar_t bom = 0xFEFF;
    DWORD written = 0;
    const DWORD bodyBytes = static_cast<DWORD>(body.size() * sizeof(wchar_t));
    bool ok = (WriteFile(hFile, &bom, sizeof(bom), &written, nullptr) && written == sizeof(bom));
    if (ok && bodyBytes > 0) {
        ok = (WriteFile(hFile, body.data(), bodyBytes, &written, nullptr) && written == bodyBytes);
    }
    if (ok) {
        FlushFileBuffers(hFile);
    }
    CloseHandle(hFile);

    if (!ok || !MoveFileExW(tmpPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    return true;
}

static std::wstring SanitizeIniValueW(std::wstring s) {
    for (wchar_t& ch : s) {
        if (ch == L'\r' || ch == L'\n') ch = L' ';
    }
    return s;
}

static void SnapshotAndWriteConfigLocked() {
    if (g_iniPathW.empty()) return;
    std::lock_guard<std::mutex> diskLock(g_diskWriteMutex);

    AnnouncerConfig snap{};
    {
        std::lock_guard<std::mutex> lock(g_cfgMutex);
        snap = g_cfg;
    }

    std::wstring ini;
    ini.reserve(2048);
    auto addBool = [&ini](const wchar_t* key, bool val) {
        ini += key;
        ini += val ? L"=1\r\n" : L"=0\r\n";
        };
    auto addInt = [&ini](const wchar_t* key, int val) {
        wchar_t buf[32]{};
        std::swprintf(buf, sizeof(buf) / sizeof(buf[0]), L"%d", val);
        ini += key;
        ini += L'=';
        ini += buf;
        ini += L"\r\n";
        };
    auto addUInt = [&ini](const wchar_t* key, uint32_t val) {
        wchar_t buf[32]{};
        std::swprintf(buf, sizeof(buf) / sizeof(buf[0]), L"%u", val);
        ini += key;
        ini += L'=';
        ini += buf;
        ini += L"\r\n";
        };

    ini += L"[Settings]\r\n";
    addBool(L"KeybindsConfigured", snap.keybindsConfigured);
    addBool(L"EnableToggleKeybind", snap.enableToggleKeybind);
    addBool(L"EnableCycleAudioKeybind", snap.enableCycleAudioKeybind);
    addBool(L"EnableOnLaunch", snap.enableOnLaunch);
    addInt(L"ToggleModKey", snap.toggleModBind.vk);
    addUInt(L"ToggleModMods", snap.toggleModBind.mods);
    addInt(L"MenuKey", snap.menuBind.vk);
    addUInt(L"MenuMods", snap.menuBind.mods);
    addInt(L"CycleAudioKey", snap.cycleAudioBind.vk);
    addUInt(L"CycleAudioMods", snap.cycleAudioBind.mods);

    addInt(L"AudioChoice", static_cast<int>(snap.audioChoice));
    addBool(L"StopPreviousOnRetrigger", snap.stopPreviousOnRetrigger);
    addBool(L"ReplayOnStageSelectBackout", snap.replayOnStageSelectBackout);
    addBool(L"ReplayOnSideSelectBackout", snap.replayOnSideSelectBackout);
    addBool(L"ReplayOnReturnFromMatch", snap.replayOnReturnFromMatch);

    addBool(L"ShowStartupBadge", snap.showStartupBadge);
    addInt(L"StartupBadgeSeconds", snap.startupBadgeSeconds);
    addInt(L"BadgeAnchor", snap.badgeAnchor);
    addInt(L"BadgePosX", snap.badgeCustomX);
    addInt(L"BadgePosY", snap.badgeCustomY);

    addBool(L"ShowStatusToast", snap.showStatusToast);
    addInt(L"StatusToastSeconds", snap.statusToastSeconds);
    addInt(L"StatusToastAnchor", snap.statusToastAnchor);
    addInt(L"StatusToastPosX", snap.statusToastCustomX);
    addInt(L"StatusToastPosY", snap.statusToastCustomY);

    addBool(L"CheckForUpdatesOnLaunch", snap.checkForUpdatesOnLaunch);
    addBool(L"KeepOldBackups", snap.keepOldBackups);

    ini += L"\r\n[Labels]\r\n";
    ini += L"Audio1="; ini += SanitizeIniValueW(Utf8ToWide(snap.labelAudio1.empty() ? std::string(kDefaultLabel1) : snap.labelAudio1)); ini += L"\r\n";
    ini += L"Audio2="; ini += SanitizeIniValueW(Utf8ToWide(snap.labelAudio2.empty() ? std::string(kDefaultLabel2) : snap.labelAudio2)); ini += L"\r\n";

    if (!snap.customUpdateUrl.empty()) {
        ini += L"\r\n[Updates]\r\nUpdateUrl=";
        ini += SanitizeIniValueW(Utf8ToWide(snap.customUpdateUrl));
        ini += L"\r\n";
    }

    AtomicWriteUtf16Ini(g_iniPathW, ini);
}

static DWORD WINAPI ConfigWriterThread(LPVOID) {
    while (!g_shuttingDown.load(std::memory_order_acquire) && g_configSaveEvent &&
        WaitForSingleObject(g_configSaveEvent, INFINITE) == WAIT_OBJECT_0) {
        if (g_shuttingDown.load(std::memory_order_acquire)) break;
        Sleep(200); // Coalesce rapid edits into a single off-thread atomic disk write
        ResetEvent(g_configSaveEvent);
        if (!g_configDirty.exchange(false, std::memory_order_acq_rel)) continue;
        SnapshotAndWriteConfigLocked();
    }
    return 0;
}

static void SaveConfig() {
    {
        std::lock_guard<std::mutex> lock(g_cfgMutex);
        SyncFastConfigAtomicsLocked(g_cfg);
    }
    if (g_configSaveEvent && !g_shuttingDown.load(std::memory_order_acquire)) {
        g_configDirty.store(true, std::memory_order_release);
        SetEvent(g_configSaveEvent);
        return;
    }
    SnapshotAndWriteConfigLocked();
}

static void FlushPendingConfigSync() {
    if (!g_configDirty.exchange(false, std::memory_order_acq_rel)) return;
    SnapshotAndWriteConfigLocked();
}

static void CycleAudioChoice() {
    {
        std::lock_guard<std::mutex> lock(g_cfgMutex);
        const int next = (static_cast<int>(g_cfg.audioChoice) + 1) % 3;
        g_cfg.audioChoice = static_cast<AudioChoice>(next);
        SyncFastConfigAtomicsLocked(g_cfg);
    }
    SaveConfig();
    g_statusToastSeq.fetch_add(1, std::memory_order_release);
}

// ------------------------- In-Game GitHub Releases Update Checker -------------------------

enum class UpdateState : int {
    Idle = 0,
    Checking = 1,
    UpToDate = 2,
    Available = 3,
    Downloading = 4,
    Installed = 5,
    Error = 6
};

struct UpdateInfo {
    UpdateState state = UpdateState::Idle;
    std::string latestVersion;
    std::string changelog;
    std::string downloadUrl;
    std::string releasePageUrl;
    std::string statusMessage;
    std::string backupAsiName;
    std::string backupIniName;
    uint64_t bytesDownloaded = 0;
    uint64_t totalBytes = 0;
};

static std::mutex g_updateMutex;
static UpdateInfo g_updateInfo;
static std::atomic<bool> g_updatePopupOpen{ false };
static std::atomic<bool> g_updateWorkerRunning{ false };
static std::atomic<bool> g_updateInstalledInSession{ false };
static std::atomic<uint64_t> g_updateInfoVersion{ 1 };

static std::wstring GetParentDirW(const std::wstring& fullPath) {
    const size_t slash = fullPath.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return L"";
    return fullPath.substr(0, slash + 1);
}

static std::string NormalizeVersionTag(const std::string& raw) {
    std::string s = TrimWhitespace(raw.c_str());
    if (!s.empty() && (s[0] == 'v' || s[0] == 'V')) {
        s.erase(s.begin());
    }
    return s;
}

static bool ParseSemVer(const std::string& raw, int outParts[3], bool* outHasPrerelease = nullptr) {
    outParts[0] = outParts[1] = outParts[2] = 0;
    if (outHasPrerelease) *outHasPrerelease = false;
    const std::string s = NormalizeVersionTag(raw);
    if (s.empty()) return false;

    int part = 0;
    bool hasDigitsInPart = false;
    bool anyDigits = false;
    for (size_t i = 0; i < s.size() && part < 3; ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (std::isdigit(c)) {
            if (outParts[part] > 100000000) return false; // Prevent signed overflow
            outParts[part] = outParts[part] * 10 + static_cast<int>(c - '0');
            hasDigitsInPart = true;
            anyDigits = true;
        }
        else if (c == '.') {
            if (!hasDigitsInPart) return false;
            ++part;
            hasDigitsInPart = false;
        }
        else if (c == '-') {
            if (outHasPrerelease) *outHasPrerelease = true;
            break;
        }
        else {
            break;
        }
    }
    return anyDigits && hasDigitsInPart;
}

static bool IsRemoteVersionNewer(const std::string& remoteVer, const std::string& localVer) {
    int r[3]{}, l[3]{};
    bool rPre = false, lPre = false;
    if (!ParseSemVer(remoteVer, r, &rPre) || !ParseSemVer(localVer, l, &lPre)) return false;
    for (int i = 0; i < 3; ++i) {
        if (r[i] != l[i]) return r[i] > l[i];
    }
    // Stable release (e.g. 1.2.0) is newer than prerelease (e.g. 1.2.0-beta)
    return lPre && !rPre;
}

static bool ParseHex4(const std::string& s, size_t pos, size_t end, uint32_t& outVal) {
    if (pos + 4 > end) return false;
    uint32_t code = 0;
    for (int k = 0; k < 4; ++k) {
        const char hc = s[pos + static_cast<size_t>(k)];
        code <<= 4;
        if (hc >= '0' && hc <= '9') code |= static_cast<uint32_t>(hc - '0');
        else if (hc >= 'a' && hc <= 'f') code |= static_cast<uint32_t>(10 + hc - 'a');
        else if (hc >= 'A' && hc <= 'F') code |= static_cast<uint32_t>(10 + hc - 'A');
        else return false;
    }
    outVal = code;
    return true;
}

static void AppendUtf8Codepoint(std::string& out, uint32_t cp) {
    if (cp < 0x80u) {
        out.push_back(static_cast<char>(cp));
    }
    else if (cp < 0x800u) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
    else if (cp < 0x10000u) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
    else if (cp <= 0x10FFFFu) {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

static bool ExtractJsonStringAt(const std::string& json, size_t startPos, size_t endPos, std::string& outVal, size_t* outEndPos = nullptr) {
    const size_t limit = (endPos < json.size()) ? endPos : json.size();
    if (startPos >= limit || json[startPos] != '"') return false;
    std::string res;
    size_t i = startPos + 1;
    while (i < limit) {
        const char c = json[i++];
        if (c == '"') {
            outVal = std::move(res);
            if (outEndPos) *outEndPos = i;
            return true;
        }
        if (c == '\\' && i < limit) {
            const char esc = json[i++];
            switch (esc) {
            case '"':  res.push_back('"'); break;
            case '\\': res.push_back('\\'); break;
            case '/':  res.push_back('/'); break;
            case 'b':  res.push_back('\b'); break;
            case 'f':  res.push_back('\f'); break;
            case 'n':  res.push_back('\n'); break;
            case 'r':  break; // Normalize CRLF to LF for ImGui display
            case 't':  res.push_back('\t'); break;
            case 'u': {
                uint32_t code = 0;
                if (ParseHex4(json, i, limit, code)) {
                    i += 4;
                    // Decode UTF-16 surrogate pairs (e.g. emojis in GitHub release notes)
                    if (code >= 0xD800u && code <= 0xDBFFu &&
                        i + 6 <= limit && json[i] == '\\' && json[i + 1] == 'u') {
                        uint32_t low = 0;
                        if (ParseHex4(json, i + 2, limit, low) && low >= 0xDC00u && low <= 0xDFFFu) {
                            i += 6;
                            code = 0x10000u + (((code - 0xD800u) << 10) | (low - 0xDC00u));
                        }
                    }
                    if (code < 0xD800u || code > 0xDFFFu) {
                        AppendUtf8Codepoint(res, code);
                    }
                }
                break;
            }
            default:
                res.push_back(esc);
                break;
            }
        }
        else if (c != '\r') {
            res.push_back(c);
        }
    }
    return false;
}

static size_t SkipJsonWhitespace(const std::string& json, size_t pos, size_t end) {
    while (pos < end && std::isspace(static_cast<unsigned char>(json[pos]))) ++pos;
    return pos;
}

static size_t SkipJsonString(const std::string& json, size_t pos, size_t end) {
    if (pos >= end || json[pos] != '"') return pos;
    ++pos;
    while (pos < end) {
        const char c = json[pos++];
        if (c == '\\') {
            if (pos < end) ++pos;
        }
        else if (c == '"') {
            return pos;
        }
    }
    return end;
}

static size_t SkipJsonValue(const std::string& json, size_t pos, size_t end) {
    pos = SkipJsonWhitespace(json, pos, end);
    if (pos >= end) return end;

    const char c = json[pos];
    if (c == '"') {
        return SkipJsonString(json, pos, end);
    }
    if (c == '{' || c == '[') {
        int depth = 0;
        while (pos < end) {
            const char ch = json[pos];
            if (ch == '"') {
                pos = SkipJsonString(json, pos, end);
                continue;
            }
            if (ch == '{' || ch == '[') ++depth;
            else if (ch == '}' || ch == ']') {
                --depth;
                ++pos;
                if (depth == 0) return pos;
                continue;
            }
            ++pos;
        }
        return end;
    }
    while (pos < end && json[pos] != ',' && json[pos] != '}' && json[pos] != ']' &&
        !std::isspace(static_cast<unsigned char>(json[pos]))) {
        ++pos;
    }
    return pos;
}

static bool FindJsonObjectFieldValue(
    const std::string& json,
    size_t objStart,
    size_t objEnd,
    const char* targetKey,
    size_t& outValStart,
    size_t& outValEnd
) {
    size_t p = SkipJsonWhitespace(json, objStart, objEnd);
    if (p >= objEnd || json[p] != '{') return false;
    ++p;

    while (p < objEnd) {
        p = SkipJsonWhitespace(json, p, objEnd);
        if (p >= objEnd || json[p] == '}') return false;
        if (json[p] != '"') return false;

        std::string key;
        size_t afterKey = 0;
        if (!ExtractJsonStringAt(json, p, objEnd, key, &afterKey)) return false;

        p = SkipJsonWhitespace(json, afterKey, objEnd);
        if (p >= objEnd || json[p] != ':') return false;
        p = SkipJsonWhitespace(json, p + 1, objEnd);

        const size_t valStart = p;
        const size_t valEnd = SkipJsonValue(json, valStart, objEnd);
        if (key == targetKey) {
            outValStart = valStart;
            outValEnd = valEnd;
            return true;
        }

        p = SkipJsonWhitespace(json, valEnd, objEnd);
        if (p < objEnd && json[p] == ',') ++p;
    }
    return false;
}

static bool ExtractJsonObjectFieldString(
    const std::string& json,
    size_t objStart,
    size_t objEnd,
    const char* key,
    std::string& outVal
) {
    size_t valStart = 0, valEnd = 0;
    if (!FindJsonObjectFieldValue(json, objStart, objEnd, key, valStart, valEnd)) return false;
    if (valStart >= valEnd || json[valStart] != '"') return false;
    return ExtractJsonStringAt(json, valStart, valEnd, outVal);
}

static std::string ExtractReleaseAssetDownloadUrl(const std::string& json) {
    size_t assetsStart = 0, assetsEnd = 0;
    if (!FindJsonObjectFieldValue(json, 0, json.size(), "assets", assetsStart, assetsEnd)) return {};
    if (assetsStart >= assetsEnd || json[assetsStart] != '[') return {};

    const std::string wantedLower = ToLowerAscii(kReleaseAssetName);
    std::string fallbackAsiUrl;
    size_t p = assetsStart + 1;

    while (p < assetsEnd) {
        p = SkipJsonWhitespace(json, p, assetsEnd);
        if (p >= assetsEnd || json[p] == ']') break;

        const size_t itemStart = p;
        const size_t itemEnd = SkipJsonValue(json, itemStart, assetsEnd);
        if (itemStart < itemEnd && json[itemStart] == '{') {
            std::string assetName;
            std::string dlUrl;
            if (ExtractJsonObjectFieldString(json, itemStart, itemEnd, "name", assetName) &&
                ExtractJsonObjectFieldString(json, itemStart, itemEnd, "browser_download_url", dlUrl) &&
                IsHttpOrHttpsUrl(dlUrl, kIsTestBuild)) {
                const std::string nameLower = ToLowerAscii(assetName);
                if (nameLower == wantedLower) {
                    return dlUrl;
                }
                if (fallbackAsiUrl.empty() && nameLower.size() >= 4 &&
                    nameLower.compare(nameLower.size() - 4, 4, ".asi") == 0) {
                    fallbackAsiUrl = dlUrl;
                }
            }
        }

        p = SkipJsonWhitespace(json, itemEnd, assetsEnd);
        if (p < assetsEnd && json[p] == ',') ++p;
    }
    return fallbackAsiUrl;
}

static void SetUpdateErrorState(bool isManual, const std::string& err) {
    {
        std::lock_guard<std::mutex> lock(g_updateMutex);
        if (isManual) {
            g_updateInfo.state = UpdateState::Error;
            g_updateInfo.statusMessage = err;
        }
        else {
            g_updateInfo.state = UpdateState::Idle;
            g_updateInfo.statusMessage.clear();
        }
        g_updateInfoVersion.fetch_add(1, std::memory_order_release);
    }
    g_updateWorkerRunning.store(false, std::memory_order_release);
}

// Uses https:// for GitHub Releases (and allows http:// only when kIsTestBuild is true)
static bool WinHttpRequestToMemoryOrFile(
    const std::string& urlUtf8,
    std::string* outBody,
    const std::wstring* outFilePath,
    bool trackDownloadProgress,
    std::string& outError
) {
    if (!IsHttpOrHttpsUrl(urlUtf8, kIsTestBuild)) {
        outError = "Unsupported or invalid update URL scheme.";
        return false;
    }
    const std::wstring urlW = Utf8ToWide(urlUtf8);
    if (urlW.empty()) {
        outError = "Invalid URL.";
        return false;
    }

    URL_COMPONENTSW uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t hostBuf[256]{};
    wchar_t pathBuf[2048]{};
    wchar_t extraBuf[2048]{};
    uc.lpszHostName = hostBuf;
    uc.dwHostNameLength = static_cast<DWORD>(sizeof(hostBuf) / sizeof(hostBuf[0]));
    uc.lpszUrlPath = pathBuf;
    uc.dwUrlPathLength = static_cast<DWORD>(sizeof(pathBuf) / sizeof(pathBuf[0]));
    uc.lpszExtraInfo = extraBuf;
    uc.dwExtraInfoLength = static_cast<DWORD>(sizeof(extraBuf) / sizeof(extraBuf[0]));

    if (!WinHttpCrackUrl(urlW.c_str(), static_cast<DWORD>(urlW.size()), 0, &uc)) {
        outError = "Failed to parse update URL.";
        return false;
    }
    if (uc.nScheme != INTERNET_SCHEME_HTTPS && !(kIsTestBuild && uc.nScheme == INTERNET_SCHEME_HTTP)) {
        outError = "Unsupported URL scheme.";
        return false;
    }

    const bool isHttps = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    const std::wstring host(uc.lpszHostName, uc.dwHostNameLength);
    std::wstring path(uc.lpszUrlPath, uc.dwUrlPathLength);
    if (path.empty()) path = L"/";
    if (uc.dwExtraInfoLength > 0) {
        path.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    }

    const std::wstring userAgent = L"TK8-WelcomeAnnouncer-ASI/" + Utf8ToWide(kModVersion);
    HINTERNET hSession = WinHttpOpen(
        userAgent.c_str(),
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0
    );
    if (!hSession) {
        outError = "WinHTTP session failed.";
        return false;
    }

    WinHttpSetTimeouts(hSession, 6000, 8000, 10000, 20000);
    DWORD redirectPolicy = kIsTestBuild
        ? WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS
        : WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    WinHttpSetOption(hSession, WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy, sizeof(redirectPolicy));

    bool ok = false;
    HINTERNET hConnect = WinHttpConnect(hSession, host.c_str(), uc.nPort, 0);
    if (hConnect) {
        const DWORD reqFlags = isHttps ? WINHTTP_FLAG_SECURE : 0;
        HINTERNET hRequest = WinHttpOpenRequest(
            hConnect,
            L"GET",
            path.c_str(),
            nullptr,
            WINHTTP_NO_REFERER,
            WINHTTP_DEFAULT_ACCEPT_TYPES,
            reqFlags
        );
        if (hRequest) {
            const wchar_t* headers = outFilePath
                ? L"Accept: application/octet-stream\r\n"
                : L"Accept: application/vnd.github+json\r\n";

            if (WinHttpSendRequest(hRequest, headers, static_cast<DWORD>(-1), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                WinHttpReceiveResponse(hRequest, nullptr)) {
                DWORD statusCode = 0;
                DWORD statusSize = sizeof(statusCode);
                WinHttpQueryHeaders(
                    hRequest,
                    WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                    WINHTTP_HEADER_NAME_BY_INDEX,
                    &statusCode,
                    &statusSize,
                    WINHTTP_NO_HEADER_INDEX
                );

                if (statusCode == 200) {
                    wchar_t lenBuf[64]{};
                    DWORD lenBufBytes = sizeof(lenBuf);
                    uint64_t contentLen = 0;
                    if (WinHttpQueryHeaders(
                        hRequest,
                        WINHTTP_QUERY_CONTENT_LENGTH,
                        WINHTTP_HEADER_NAME_BY_INDEX,
                        lenBuf,
                        &lenBufBytes,
                        WINHTTP_NO_HEADER_INDEX
                    )) {
                        contentLen = std::wcstoull(lenBuf, nullptr, 10);
                    }
                    constexpr uint64_t kMaxDiskDownloadBytes = 64ull * 1024ull * 1024ull;
                    if (outFilePath && contentLen > kMaxDiskDownloadBytes) {
                        outError = "Update file exceeds maximum allowed size.";
                    }
                    else {
                        if (trackDownloadProgress) {
                            std::lock_guard<std::mutex> lock(g_updateMutex);
                            g_updateInfo.bytesDownloaded = 0;
                            g_updateInfo.totalBytes = contentLen;
                            g_updateInfoVersion.fetch_add(1, std::memory_order_release);
                        }

                        HANDLE hFile = INVALID_HANDLE_VALUE;
                        if (outFilePath) {
                            hFile = CreateFileW(
                                outFilePath->c_str(),
                                GENERIC_WRITE,
                                0,
                                nullptr,
                                CREATE_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL,
                                nullptr
                            );
                        }

                        if (!outFilePath || hFile != INVALID_HANDLE_VALUE) {
                            bool readOk = true;
                            uint64_t totalRead = 0;
                            std::vector<char> chunk(16384);

                            while (!g_shuttingDown.load(std::memory_order_acquire)) {
                                DWORD avail = 0;
                                if (!WinHttpQueryDataAvailable(hRequest, &avail)) {
                                    readOk = false;
                                    break;
                                }
                                if (avail == 0) break;

                                DWORD toRead = (avail > chunk.size()) ? static_cast<DWORD>(chunk.size()) : avail;
                                DWORD didRead = 0;
                                if (!WinHttpReadData(hRequest, chunk.data(), toRead, &didRead)) {
                                    readOk = false;
                                    break;
                                }
                                if (didRead == 0) break;

                                totalRead += didRead;
                                if (outBody) {
                                    if (totalRead > 2u * 1024u * 1024u) {
                                        readOk = false;
                                        outError = "Release response too large.";
                                        break;
                                    }
                                    outBody->append(chunk.data(), didRead);
                                }
                                if (hFile != INVALID_HANDLE_VALUE) {
                                    if (totalRead > kMaxDiskDownloadBytes) {
                                        readOk = false;
                                        outError = "Update download exceeded maximum allowed size.";
                                        break;
                                    }
                                    DWORD written = 0;
                                    if (!WriteFile(hFile, chunk.data(), didRead, &written, nullptr) || written != didRead) {
                                        readOk = false;
                                        outError = "Failed writing temporary update file.";
                                        break;
                                    }
                                }
                                if (trackDownloadProgress) {
                                    std::lock_guard<std::mutex> lock(g_updateMutex);
                                    g_updateInfo.bytesDownloaded = totalRead;
                                    g_updateInfoVersion.fetch_add(1, std::memory_order_release);
                                }
                            }

                            if (hFile != INVALID_HANDLE_VALUE) {
                                if (readOk) FlushFileBuffers(hFile);
                                CloseHandle(hFile);
                            }
                            if (g_shuttingDown.load(std::memory_order_acquire)) {
                                outError = "Download cancelled on shutdown.";
                            }
                            else if (readOk && totalRead > 0 && (contentLen == 0 || totalRead == contentLen)) {
                                ok = true;
                            }
                            else if (outError.empty()) {
                                outError = (contentLen > 0 && totalRead != contentLen)
                                    ? "Download truncated before completion."
                                    : "Download interrupted or empty response.";
                            }
                        }
                        else {
                            outError = "Could not create temporary update file.";
                        }
                    }
                }
                else {
                    char msg[64]{};
                    std::snprintf(msg, sizeof(msg), "Server returned HTTP %lu.", statusCode);
                    outError = msg;
                }
            }
            else {
                outError = "Unable to reach update server.";
            }
            WinHttpCloseHandle(hRequest);
        }
        else {
            outError = "Failed to create HTTP request.";
        }
        WinHttpCloseHandle(hConnect);
    }
    else {
        outError = "Failed to connect to update server.";
    }

    WinHttpCloseHandle(hSession);
    return ok;
}

static void CleanupStaleUpdateFilesOnLaunch() {
    if (g_modulePathW.empty()) return;

    DeleteFileW((g_modulePathW + L".tmp").c_str());
    DeleteFileW((g_modulePathW + L".old_tmp").c_str());

    bool keepBackups = true;
    {
        std::lock_guard<std::mutex> lock(g_cfgMutex);
        keepBackups = g_cfg.keepOldBackups;
    }
    if (keepBackups) return;

    const std::wstring dir = GetParentDirW(g_modulePathW);
    const std::wstring prefixW = Utf8ToWide(kBackupPrefix);
    const std::wstring patterns[2] = {
        dir + prefixW + L"_v*.asi.old",
        dir + prefixW + L"_v*.ini.old"
    };
    for (const auto& pat : patterns) {
        WIN32_FIND_DATAW fd{};
        HANDLE hFind = FindFirstFileW(pat.c_str(), &fd);
        if (hFind != INVALID_HANDLE_VALUE) {
            do {
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                    DeleteFileW((dir + fd.cFileName).c_str());
                }
            } while (FindNextFileW(hFind, &fd));
            FindClose(hFind);
        }
    }
}

static DWORD WINAPI UpdateCheckThread(LPVOID param) {
    const bool isManual = (param != nullptr);

    if (g_updateInstalledInSession.load(std::memory_order_acquire)) {
        {
            std::lock_guard<std::mutex> lock(g_updateMutex);
            g_updateInfo.state = UpdateState::Installed;
            g_updateInfo.statusMessage = "Update already installed (v" + g_updateInfo.latestVersion + "). Restart Tekken 8 to apply.";
            g_updateInfoVersion.fetch_add(1, std::memory_order_release);
        }
        g_updateWorkerRunning.store(false, std::memory_order_release);
        return 0;
    }

    std::string targetUrl = kDefaultUpdateApiUrl;
    if constexpr (kIsTestBuild) {
        std::lock_guard<std::mutex> lock(g_cfgMutex);
        if (!g_cfg.customUpdateUrl.empty()) {
            targetUrl = g_cfg.customUpdateUrl;
        }
    }

    std::string body;
    std::string err;
    if (!WinHttpRequestToMemoryOrFile(targetUrl, &body, nullptr, false, err)) {
        SetUpdateErrorState(isManual, err);
        return 0;
    }

    std::string tagName;
    if (!ExtractJsonObjectFieldString(body, 0, body.size(), "tag_name", tagName) || tagName.empty()) {
        SetUpdateErrorState(isManual, "Invalid release metadata (missing tag_name).");
        return 0;
    }

    std::string changelog;
    ExtractJsonObjectFieldString(body, 0, body.size(), "body", changelog);
    if (changelog.empty()) changelog = "No changelog provided for this release.";

    std::string htmlUrl;
    if (!ExtractJsonObjectFieldString(body, 0, body.size(), "html_url", htmlUrl) ||
        !IsHttpOrHttpsUrl(htmlUrl, kIsTestBuild)) {
        htmlUrl = kDefaultReleasePageUrl;
    }

    const std::string assetUrl = ExtractReleaseAssetDownloadUrl(body);
    const std::string cleanRemote = NormalizeVersionTag(tagName);

    if (IsRemoteVersionNewer(cleanRemote, kModVersion)) {
        {
            std::lock_guard<std::mutex> lock(g_updateMutex);
            g_updateInfo.state = UpdateState::Available;
            g_updateInfo.latestVersion = cleanRemote;
            g_updateInfo.changelog = changelog;
            g_updateInfo.downloadUrl = assetUrl;
            g_updateInfo.releasePageUrl = htmlUrl;
            g_updateInfo.statusMessage = "Update available: v" + cleanRemote;
            g_updateInfo.bytesDownloaded = 0;
            g_updateInfo.totalBytes = 0;
            g_updateInfoVersion.fetch_add(1, std::memory_order_release);
        }
        g_updatePopupOpen.store(true, std::memory_order_release);
    }
    else {
        std::lock_guard<std::mutex> lock(g_updateMutex);
        g_updateInfo.state = UpdateState::UpToDate;
        g_updateInfo.latestVersion = cleanRemote;
        g_updateInfo.statusMessage = "Up to date (v" + std::string(kModVersion) + ")";
        g_updateInfoVersion.fetch_add(1, std::memory_order_release);
    }

    g_updateWorkerRunning.store(false, std::memory_order_release);
    return 0;
}

static bool VerifyDownloadedBinaryHeader(const std::wstring& tmpPath, std::string& outError) {
    HANDLE h = CreateFileW(tmpPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        outError = "Could not open downloaded file for verification.";
        return false;
    }

    LARGE_INTEGER fileSize{};
    const bool gotSize = GetFileSizeEx(h, &fileSize) != 0;
    unsigned char buf[4096]{};
    DWORD bytesRead = 0;
    const bool readOk = ReadFile(h, buf, sizeof(buf), &bytesRead, nullptr) != 0;
    CloseHandle(h);

    const LONGLONG minBytes = kIsTestBuild ? 2 : 4096;
    if (!gotSize || fileSize.QuadPart < minBytes || !readOk || bytesRead < 2 || buf[0] != 'M' || buf[1] != 'Z') {
        outError = "Downloaded file failed PE (MZ) verification.";
        return false;
    }

    if constexpr (!kIsTestBuild) {
        if (bytesRead < sizeof(IMAGE_DOS_HEADER)) {
            outError = "Downloaded file has truncated DOS header.";
            return false;
        }
        IMAGE_DOS_HEADER dos{};
        std::memcpy(&dos, buf, sizeof(dos));
        if (dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew <= 0 ||
            static_cast<size_t>(dos.e_lfanew) + sizeof(DWORD) + sizeof(IMAGE_FILE_HEADER) > bytesRead) {
            outError = "Downloaded file failed PE header layout verification.";
            return false;
        }
        DWORD ntSig = 0;
        IMAGE_FILE_HEADER fileHdr{};
        std::memcpy(&ntSig, buf + dos.e_lfanew, sizeof(ntSig));
        std::memcpy(&fileHdr, buf + dos.e_lfanew + sizeof(DWORD), sizeof(fileHdr));
        if (ntSig != IMAGE_NT_SIGNATURE ||
            fileHdr.Machine != IMAGE_FILE_MACHINE_AMD64 ||
            (fileHdr.Characteristics & IMAGE_FILE_DLL) == 0) {
            outError = "Downloaded file is not a valid x64 DLL/ASI binary.";
            return false;
        }
    }

    return true;
}

static DWORD WINAPI UpdateDownloadThread(LPVOID) {
    if (g_updateInstalledInSession.load(std::memory_order_acquire)) {
        g_updateWorkerRunning.store(false, std::memory_order_release);
        return 0;
    }

    std::string dlUrl;
    std::string targetVer;
    {
        std::lock_guard<std::mutex> lock(g_updateMutex);
        dlUrl = g_updateInfo.downloadUrl;
        targetVer = g_updateInfo.latestVersion;
        g_updateInfo.state = UpdateState::Downloading;
        g_updateInfo.statusMessage = "Downloading v" + targetVer + "...";
        g_updateInfo.bytesDownloaded = 0;
        g_updateInfo.totalBytes = 0;
        g_updateInfoVersion.fetch_add(1, std::memory_order_release);
    }

    if (dlUrl.empty() || g_modulePathW.empty()) {
        SetUpdateErrorState(true, "Release asset download URL not found.");
        return 0;
    }

    const std::wstring tmpPath = g_modulePathW + L".tmp";
    std::string err;
    if (!WinHttpRequestToMemoryOrFile(dlUrl, nullptr, &tmpPath, true, err)) {
        DeleteFileW(tmpPath.c_str());
        SetUpdateErrorState(true, err);
        return 0;
    }

    if (!VerifyDownloadedBinaryHeader(tmpPath, err)) {
        DeleteFileW(tmpPath.c_str());
        SetUpdateErrorState(true, err);
        return 0;
    }

    bool keepBackups = true;
    {
        std::lock_guard<std::mutex> lock(g_cfgMutex);
        keepBackups = g_cfg.keepOldBackups;
    }

    FlushPendingConfigSync();

    const std::wstring dir = GetParentDirW(g_modulePathW);
    const std::string verTag = NormalizeVersionTag(kModVersion);
    const std::string backupAsiUtf8 = std::string(kBackupPrefix) + "_v" + verTag + ".asi.old";
    const std::string backupIniUtf8 = std::string(kBackupPrefix) + "_v" + verTag + ".ini.old";

    const std::wstring backupAsiPath = keepBackups
        ? (dir + Utf8ToWide(backupAsiUtf8))
        : (g_modulePathW + L".old_tmp");

    if (!MoveFileExW(g_modulePathW.c_str(), backupAsiPath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(tmpPath.c_str());
        SetUpdateErrorState(true, "Failed to rename active .asi (check folder permissions).");
        return 0;
    }

    if (!MoveFileExW(tmpPath.c_str(), g_modulePathW.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        MoveFileExW(backupAsiPath.c_str(), g_modulePathW.c_str(), MOVEFILE_REPLACE_EXISTING);
        DeleteFileW(tmpPath.c_str());
        SetUpdateErrorState(true, "Failed to install downloaded .asi; original restored.");
        return 0;
    }

    bool iniBackedUp = false;
    if (keepBackups && !g_iniPathW.empty()) {
        const std::wstring backupIniPath = dir + Utf8ToWide(backupIniUtf8);
        std::lock_guard<std::mutex> diskLock(g_diskWriteMutex);
        iniBackedUp = (CopyFileW(g_iniPathW.c_str(), backupIniPath.c_str(), FALSE) != 0);
    }

    g_updateInstalledInSession.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(g_updateMutex);
        g_updateInfo.state = UpdateState::Installed;
        g_updateInfo.statusMessage = "Update installed (v" + targetVer + "). Restart Tekken 8 to apply.";
        g_updateInfo.backupAsiName = keepBackups ? backupAsiUtf8 : "";
        g_updateInfo.backupIniName = (keepBackups && iniBackedUp) ? backupIniUtf8 : "";
        g_updateInfoVersion.fetch_add(1, std::memory_order_release);
    }

    g_updateWorkerRunning.store(false, std::memory_order_release);
    return 0;
}

static void StartUpdateCheckAsync(bool isManual) {
    if (g_shuttingDown.load(std::memory_order_acquire)) return;
    if (g_updateWorkerRunning.exchange(true, std::memory_order_acq_rel)) return;
    {
        std::lock_guard<std::mutex> lock(g_updateMutex);
        g_updateInfo.state = UpdateState::Checking;
        g_updateInfo.statusMessage = "Checking for updates...";
        g_updateInfoVersion.fetch_add(1, std::memory_order_release);
    }
    HANDLE h = CreateThread(nullptr, 0, UpdateCheckThread, isManual ? reinterpret_cast<LPVOID>(1) : nullptr, 0, nullptr);
    if (h) CloseHandle(h);
    else SetUpdateErrorState(isManual, "Failed to start update check thread.");
}

static void StartUpdateDownloadAsync() {
    if (g_shuttingDown.load(std::memory_order_acquire)) return;
    if (g_updateInstalledInSession.load(std::memory_order_acquire)) return;
    if (g_updateWorkerRunning.exchange(true, std::memory_order_acq_rel)) return;
    HANDLE h = CreateThread(nullptr, 0, UpdateDownloadThread, nullptr, 0, nullptr);
    if (h) CloseHandle(h);
    else SetUpdateErrorState(true, "Failed to start update download thread.");
}

// ------------------------- Patch-Resistant UE5 Runtime Resolver -------------------------

template <typename T>
struct GObjectsPtrTraits { using PtrType = decltype(std::declval<T&>().operator->()); };

template <typename T>
struct GObjectsPtrTraits<T*> { using PtrType = T*; };

using GObjectsPtr = typename GObjectsPtrTraits<decltype(SDK::UObject::GObjects)>::PtrType;

struct FChunkedArrayHeader {
    uintptr_t Objects;
    uintptr_t PreAllocated;
    int32_t MaxElements;
    int32_t NumElements;
    int32_t MaxChunks;
    int32_t NumChunks;
};

struct FNamePoolHeader {
    uint64_t Lock;
    uint32_t CurrentBlock;
    uint32_t CurrentByteCursor;
    uint8_t* Blocks[1];
};

static GObjectsPtr g_gobjects = nullptr;
static FNamePoolHeader* g_namePool = nullptr;

static SDK::UClass* g_userWidgetClass = nullptr;
static SDK::UClass* g_charSelectClass = nullptr;
static SDK::UClass* g_sideSelectClass = nullptr;
static SDK::UClass* g_stageSelectClass = nullptr;
static SDK::UClass* g_mainMenuClass = nullptr;
static SDK::UClass* g_akEventClass = nullptr;
static SDK::UClass* g_charSelectCamClass = nullptr;
static SDK::UClass* g_soundPosActorClass = nullptr;
static SDK::UObject* g_kismetSysLibCDO = nullptr;
static SDK::UObject* g_polarisSoundLibCDO = nullptr;
static SDK::UObject* g_akGameplayStaticsCDO = nullptr;
static SDK::UFunction* g_fnMakeSoftObjectPath = nullptr;
static SDK::UFunction* g_fnConvSoftObjPathToRef = nullptr;
static SDK::UFunction* g_fnLoadAssetBlocking = nullptr;
static SDK::UFunction* g_fnAkLoadData = nullptr;
static SDK::UFunction* g_fnKeyOnSoundFromActor = nullptr;
static SDK::UFunction* g_fnKeyOffSound = nullptr;
static SDK::UFunction* g_fnAkPostEventAtLoc = nullptr;
static SDK::UFunction* g_fnWidgetGetOwningPlayer = nullptr;

static bool g_gobjectsMatchedStatic = false;
static std::atomic<bool> g_resolverReady{ false };
static std::atomic<bool> g_resolverDone{ false };
static std::mutex g_resolverStatusMutex;
static char g_resolverStatus[128] = "Initializing...";

static void SetResolverStatus(const char* text) {
    std::lock_guard<std::mutex> lock(g_resolverStatusMutex);
    std::snprintf(g_resolverStatus, sizeof(g_resolverStatus), "%s", text ? text : "");
}

static std::string GetResolverStatusCopy() {
    std::lock_guard<std::mutex> lock(g_resolverStatusMutex);
    return std::string(g_resolverStatus);
}

using ProcessEventFn = void(__fastcall*)(SDK::UObject*, SDK::UFunction*, void*);
static ProcessEventFn oProcessEvent = nullptr;

static bool IsReadableMemory(const void* ptr, size_t size) {
    if (!ptr || size == 0) return false;
    uintptr_t cur = reinterpret_cast<uintptr_t>(ptr);
    if (cur < 0x10000 || cur > UINTPTR_MAX - size) return false;
    const uintptr_t end = cur + size;

    constexpr DWORD kReadableMask = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
        PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;

    while (cur < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<const void*>(cur), &mbi, sizeof(mbi)) == 0) return false;
        if (mbi.State != MEM_COMMIT) return false;
        if ((mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) return false;
        if ((mbi.Protect & kReadableMask) == 0) return false;

        const uintptr_t regionEnd = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (regionEnd <= cur) return false;
        cur = regionEnd;
    }
    return true;
}

static inline bool IsLikelyValidPtr(const void* ptr) {
    const uintptr_t p = reinterpret_cast<uintptr_t>(ptr);
    return p >= 0x10000 && p < 0x00007FFFFFFFFFFFULL;
}

static inline bool IsLikelyValidUObjectPtr(const void* ptr) {
    const uintptr_t p = reinterpret_cast<uintptr_t>(ptr);
    return p >= 0x10000 && p < 0x00007FFFFFFFFFFFULL && (p & 0x7u) == 0;
}

static constexpr uint32_t kDestroyedObjFlags = 0x00008000u | 0x00010000u; // RF_BeginDestroyed | RF_FinishDestroyed

static bool IsValidGObjectsCandidate(uintptr_t addr, bool alreadyValidatedHeader = false) {
    if (!alreadyValidatedHeader && !IsReadableMemory(reinterpret_cast<void*>(addr), sizeof(FChunkedArrayHeader))) return false;
    const auto* hdr = reinterpret_cast<const FChunkedArrayHeader*>(addr);

    if (hdr->MaxElements < 0x10000 || hdr->MaxElements > 0x2000000) return false;
    if ((hdr->MaxElements % 0x10000) != 0) return false;
    if (hdr->NumElements < 5000 || hdr->NumElements > hdr->MaxElements) return false;
    if (hdr->MaxChunks != (hdr->MaxElements / 0x10000)) return false;
    if (hdr->NumChunks <= 0 || hdr->NumChunks > hdr->MaxChunks) return false;
    if (hdr->NumChunks != ((hdr->NumElements + 0xFFFF) / 0x10000)) return false;

    const size_t ptrTableBytes = static_cast<size_t>(hdr->MaxChunks) * sizeof(uintptr_t);
    if (!IsReadableMemory(reinterpret_cast<void*>(hdr->Objects), ptrTableBytes)) return false;

    const auto* chunks = reinterpret_cast<const uintptr_t*>(hdr->Objects);
    if (!IsReadableMemory(reinterpret_cast<void*>(chunks[0]), 64)) return false;
    if (!IsReadableMemory(reinterpret_cast<void*>(chunks[hdr->NumChunks - 1]), 64)) return false;
    if (hdr->NumChunks < hdr->MaxChunks && chunks[hdr->NumChunks] != 0) return false;

    auto* candidate = reinterpret_cast<GObjectsPtr>(addr);
    SDK::UObject* o0 = candidate->GetByIndex(0);
    if (!IsReadableMemory(o0, sizeof(SDK::UObject))) return false;
    if (!IsReadableMemory(o0->Class, sizeof(SDK::UObject))) return false;
    return true;
}

static bool IsValidFNamePoolCandidate(uintptr_t addr, bool alreadyValidatedHeader = false) {
    if (!alreadyValidatedHeader && !IsReadableMemory(reinterpret_cast<void*>(addr), 0x18)) return false;
    const auto* hdr = reinterpret_cast<const FNamePoolHeader*>(addr);

    if (hdr->CurrentBlock >= 8192) return false;
    if (hdr->CurrentByteCursor == 0 || hdr->CurrentByteCursor > 0x20000) return false;

    const uint8_t* block0 = hdr->Blocks[0];
    if (!IsReadableMemory(block0, 32)) return false;

    const uint16_t h0 = *reinterpret_cast<const uint16_t*>(block0);
    if ((h0 & 1) != 0 || (h0 >> 6) != 4) return false;
    if (std::memcmp(block0 + 2, "None", 4) != 0) return false;

    const uint16_t h1 = *reinterpret_cast<const uint16_t*>(block0 + 6);
    if ((h1 & 1) != 0 || (h1 >> 6) != 12) return false;
    if (std::memcmp(block0 + 8, "ByteProperty", 12) != 0) return false;

    if (hdr->CurrentBlock > 0) {
        const size_t blocksEndOffset = offsetof(FNamePoolHeader, Blocks) +
            (static_cast<size_t>(hdr->CurrentBlock) + 1) * sizeof(uint8_t*);
        if (!IsReadableMemory(reinterpret_cast<void*>(addr), blocksEndOffset)) return false;
        if (!IsReadableMemory(hdr->Blocks[hdr->CurrentBlock], 16)) return false;
    }
    return true;
}

// Region-cached PE writable-section scanner: queries VirtualQuery once per memory region instead of per 8-byte step
template <typename Predicate>
static uintptr_t ScanWritableSections(size_t structSize, Predicate pred) {
    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    if (!base) return 0;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;

    constexpr DWORD kReadableMask = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
        PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;

    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if ((sec->Characteristics & IMAGE_SCN_MEM_WRITE) == 0) continue;
        const size_t size = sec->Misc.VirtualSize ? sec->Misc.VirtualSize : sec->SizeOfRawData;
        if (size < structSize) continue;

        uintptr_t cur = base + sec->VirtualAddress;
        const uintptr_t secEnd = cur + size;
        while (cur + structSize <= secEnd) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery(reinterpret_cast<const void*>(cur), &mbi, sizeof(mbi)) == 0) break;
            const uintptr_t regionEnd = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
            const uintptr_t scanEnd = (regionEnd < secEnd) ? regionEnd : secEnd;
            const bool readable = (mbi.State == MEM_COMMIT) &&
                ((mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) == 0) &&
                ((mbi.Protect & kReadableMask) != 0);

            if (readable && scanEnd >= cur + structSize) {
                const uintptr_t aligned = (cur + 7u) & ~uintptr_t(7u);
                const uintptr_t limit = scanEnd - structSize;
                for (uintptr_t p = aligned; p <= limit; p += 8) {
                    if (pred(p)) return p;
                }
            }
            if (regionEnd <= cur) break;
            cur = regionEnd;
        }
    }
    return 0;
}

static GObjectsPtr FindGObjects() {
    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    const uintptr_t staticAddr = base + static_cast<uintptr_t>(SDK::Offsets::GObjects);
    if (IsValidGObjectsCandidate(staticAddr)) {
        g_gobjectsMatchedStatic = true;
        return reinterpret_cast<GObjectsPtr>(staticAddr);
    }

    g_gobjectsMatchedStatic = false;
    const uintptr_t found = ScanWritableSections(sizeof(FChunkedArrayHeader), [](uintptr_t cur) {
        return IsValidGObjectsCandidate(cur, true);
        });
    return reinterpret_cast<GObjectsPtr>(found);
}

static FNamePoolHeader* FindFNamePool() {
    const uintptr_t found = ScanWritableSections(0x18, [](uintptr_t cur) {
        return IsValidFNamePoolCandidate(cur, true);
        });
    return reinterpret_cast<FNamePoolHeader*>(found);
}

static inline uint32_t GetFNameCompIdx(const SDK::FName& name) {
    uint32_t compIdx = 0;
    std::memcpy(&compIdx, &name, sizeof(uint32_t));
    return compIdx;
}

struct DecodedFNameEntry {
    const uint8_t* data = nullptr;
    uint16_t len = 0;
    bool isWide = false;
};

static inline bool ReadFNameEntry(const SDK::FName& name, DecodedFNameEntry& out) {
    if (!g_namePool) return false;

    const uint32_t compIdx = GetFNameCompIdx(name);
    const uint32_t blockIdx = compIdx >> 16;
    const uint32_t byteOffset = (compIdx & 0xFFFFu) * 2u;
    const uint32_t curBlock = g_namePool->CurrentBlock;
    if (blockIdx >= 8192 || blockIdx > curBlock) return false;

    const uint32_t blockLimit = (blockIdx == curBlock) ? g_namePool->CurrentByteCursor : 0x20000u;
    if (byteOffset + 2u > blockLimit || blockLimit > 0x20000u) return false;

    const uint8_t* block = g_namePool->Blocks[blockIdx];
    if (!IsLikelyValidPtr(block)) return false;

    const uint8_t* entry = block + byteOffset;
    const uint16_t header = *reinterpret_cast<const uint16_t*>(entry);
    const bool isWide = (header & 1u) != 0;
    const uint16_t len = header >> 6;
    const uint32_t byteLen = static_cast<uint32_t>(len) * (isWide ? 2u : 1u);
    if (byteOffset + 2u + byteLen > blockLimit) return false;

    out.data = entry + 2;
    out.len = len;
    out.isWide = isWide;
    return true;
}

static bool FNameEquals(const SDK::FName& name, const char* target, size_t targetLen) {
    DecodedFNameEntry e{};
    if (!ReadFNameEntry(name, e) || e.len != targetLen) return false;
    if (!e.isWide) return std::memcmp(e.data, target, targetLen) == 0;

    const auto* wideChars = reinterpret_cast<const wchar_t*>(e.data);
    for (size_t i = 0; i < targetLen; ++i) {
        if (wideChars[i] != static_cast<wchar_t>(static_cast<unsigned char>(target[i]))) return false;
    }
    return true;
}

template <size_t N>
static bool ObjNameEquals(const SDK::UObject* obj, const char(&literal)[N]) {
    if (!obj) return false;
    if (g_namePool) return FNameEquals(obj->Name, literal, N - 1);
    if (g_gobjectsMatchedStatic) return obj->GetName() == literal;
    return false;
}

static bool HasMissingRuntimeRefs() {
    return !g_userWidgetClass || !g_charSelectClass || !g_sideSelectClass ||
        !g_stageSelectClass || !g_mainMenuClass || !g_akEventClass ||
        !g_charSelectCamClass || !g_soundPosActorClass ||
        !g_kismetSysLibCDO || !g_polarisSoundLibCDO || !g_akGameplayStaticsCDO ||
        !g_fnMakeSoftObjectPath || !g_fnConvSoftObjPathToRef || !g_fnLoadAssetBlocking ||
        !g_fnAkLoadData || !g_fnKeyOnSoundFromActor || !g_fnKeyOffSound ||
        !g_fnAkPostEventAtLoc || !g_fnWidgetGetOwningPlayer;
}

static void RefreshMissingRuntimeRefs() {
    if (!g_gobjects || !HasMissingRuntimeRefs()) return;

    const int32_t total = g_gobjects->Num();
    for (int32_t i = 0; i < total; ++i) {
        SDK::UObject* obj = g_gobjects->GetByIndex(i);
        if (!IsLikelyValidUObjectPtr(obj) || !IsLikelyValidUObjectPtr(obj->Class)) continue;

        if (ObjNameEquals(obj->Class, "Class")) {
            if (!g_userWidgetClass && ObjNameEquals(obj, "UserWidget")) {
                g_userWidgetClass = static_cast<SDK::UClass*>(obj);
            }
            else if (!g_charSelectClass && ObjNameEquals(obj, "PolarisUMGCharSelect")) {
                g_charSelectClass = static_cast<SDK::UClass*>(obj);
            }
            else if (!g_sideSelectClass && ObjNameEquals(obj, "PolarisUMGSideSelect")) {
                g_sideSelectClass = static_cast<SDK::UClass*>(obj);
            }
            else if (!g_stageSelectClass && ObjNameEquals(obj, "PolarisUMGStageSelect")) {
                g_stageSelectClass = static_cast<SDK::UClass*>(obj);
            }
            else if (!g_mainMenuClass && ObjNameEquals(obj, "PolarisUMGMainMenu")) {
                g_mainMenuClass = static_cast<SDK::UClass*>(obj);
            }
            else if (!g_akEventClass && ObjNameEquals(obj, "AkAudioEvent")) {
                g_akEventClass = static_cast<SDK::UClass*>(obj);
            }
            else if (!g_charSelectCamClass && ObjNameEquals(obj, "PolarisCharacterSelectCameraActor")) {
                g_charSelectCamClass = static_cast<SDK::UClass*>(obj);
            }
            else if (!g_soundPosActorClass && ObjNameEquals(obj, "PolarisSoundPositionActor")) {
                g_soundPosActorClass = static_cast<SDK::UClass*>(obj);
            }
        }
        else if (IsLikelyValidUObjectPtr(obj->Outer) && ObjNameEquals(obj->Class, "Function")) {
            if (ObjNameEquals(obj->Outer, "KismetSystemLibrary")) {
                if (!g_fnMakeSoftObjectPath && ObjNameEquals(obj, "MakeSoftObjectPath")) {
                    g_fnMakeSoftObjectPath = static_cast<SDK::UFunction*>(obj);
                }
                else if (!g_fnConvSoftObjPathToRef && ObjNameEquals(obj, "Conv_SoftObjPathToSoftObjRef")) {
                    g_fnConvSoftObjPathToRef = static_cast<SDK::UFunction*>(obj);
                }
                else if (!g_fnLoadAssetBlocking && ObjNameEquals(obj, "LoadAsset_Blocking")) {
                    g_fnLoadAssetBlocking = static_cast<SDK::UFunction*>(obj);
                }
            }
            else if (ObjNameEquals(obj->Outer, "PolarisSoundBlueprintFunctionLibrary")) {
                if (!g_fnKeyOnSoundFromActor && ObjNameEquals(obj, "KeyOnSoundFromActor")) {
                    g_fnKeyOnSoundFromActor = static_cast<SDK::UFunction*>(obj);
                }
                else if (!g_fnKeyOffSound && ObjNameEquals(obj, "KeyOffSound")) {
                    g_fnKeyOffSound = static_cast<SDK::UFunction*>(obj);
                }
            }
            else if (!g_fnAkLoadData && ObjNameEquals(obj, "LoadData") && ObjNameEquals(obj->Outer, "AkAudioType")) {
                g_fnAkLoadData = static_cast<SDK::UFunction*>(obj);
            }
            else if (!g_fnAkPostEventAtLoc && ObjNameEquals(obj, "PostEventAtLocation") && ObjNameEquals(obj->Outer, "AkGameplayStatics")) {
                g_fnAkPostEventAtLoc = static_cast<SDK::UFunction*>(obj);
            }
            else if (!g_fnWidgetGetOwningPlayer && ObjNameEquals(obj, "GetOwningPlayer") && ObjNameEquals(obj->Outer, "Widget")) {
                g_fnWidgetGetOwningPlayer = static_cast<SDK::UFunction*>(obj);
            }
        }
        else if (obj->IsDefaultObject()) {
            if (!g_kismetSysLibCDO && ObjNameEquals(obj->Class, "KismetSystemLibrary")) {
                g_kismetSysLibCDO = obj;
            }
            else if (!g_polarisSoundLibCDO && ObjNameEquals(obj->Class, "PolarisSoundBlueprintFunctionLibrary")) {
                g_polarisSoundLibCDO = obj;
            }
            else if (!g_akGameplayStaticsCDO && ObjNameEquals(obj->Class, "AkGameplayStatics")) {
                g_akGameplayStaticsCDO = obj;
            }
        }

        if (!HasMissingRuntimeRefs()) break;
    }
}

static bool ResolveUnrealRuntime(void** outProcessEventAddr) {
    if (!g_gobjects) g_gobjects = FindGObjects();
    if (!g_gobjects) {
        SetResolverStatus("Failed: GObjects not found");
        return false;
    }

    if (!g_namePool) g_namePool = FindFNamePool();
    if (!g_namePool && !g_gobjectsMatchedStatic) {
        SetResolverStatus("Failed: FNamePool not found");
        return false;
    }

    g_userWidgetClass = nullptr;
    g_charSelectClass = nullptr;
    g_sideSelectClass = nullptr;
    g_stageSelectClass = nullptr;
    g_mainMenuClass = nullptr;
    g_akEventClass = nullptr;
    g_charSelectCamClass = nullptr;
    g_soundPosActorClass = nullptr;
    g_kismetSysLibCDO = nullptr;
    g_polarisSoundLibCDO = nullptr;
    g_akGameplayStaticsCDO = nullptr;
    g_fnMakeSoftObjectPath = nullptr;
    g_fnConvSoftObjPathToRef = nullptr;
    g_fnLoadAssetBlocking = nullptr;
    g_fnAkLoadData = nullptr;
    g_fnKeyOnSoundFromActor = nullptr;
    g_fnKeyOffSound = nullptr;
    g_fnAkPostEventAtLoc = nullptr;
    g_fnWidgetGetOwningPlayer = nullptr;

    RefreshMissingRuntimeRefs();

    if (!g_userWidgetClass) {
        SetResolverStatus("Failed: UserWidget class not found");
        return false;
    }

    void** vtable = *reinterpret_cast<void***>(g_userWidgetClass);
    if (IsReadableMemory(vtable, (static_cast<size_t>(SDK::Offsets::ProcessEventIdx) + 1) * sizeof(void*)) &&
        vtable[SDK::Offsets::ProcessEventIdx] != nullptr) {
        *outProcessEventAddr = vtable[SDK::Offsets::ProcessEventIdx];
        return true;
    }

    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    if (base && SDK::Offsets::ProcessEvent != 0) {
        *outProcessEventAddr = reinterpret_cast<void*>(base + SDK::Offsets::ProcessEvent);
        return true;
    }

    SetResolverStatus("Failed: ProcessEvent vtable invalid");
    return false;
}

static bool TryResolveUnrealRuntimeSEH(void** outProcessEventAddr) {
    __try {
        return ResolveUnrealRuntime(outProcessEventAddr);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// ------------------------- Shared ProcessEvent Bus & Wwise Announcer Logic -------------------------

static constexpr wchar_t kPeBusPropName[] = L"TK8_ASI_PE_BUS_V1";
static constexpr uint32_t kPeBusMagic = 0x544B3850u; // 'TK8P'
static constexpr uint32_t kPeBusVersion = 1u;

using SharedPeCallbackFn = bool(__fastcall*)(SDK::UObject*, SDK::UFunction*, void*, ProcessEventFn);

struct SharedProcessEventBus {
    uint32_t magic;
    uint32_t version;
    ProcessEventFn originalProcessEvent;
    volatile LONG callbackCount;
    SharedPeCallbackFn callbacks[32];
};

static SharedProcessEventBus* g_peBus = nullptr;

static void __fastcall SharedProcessEventDispatch(SDK::UObject* obj, SDK::UFunction* fn, void* params) {
    SharedProcessEventBus* bus = g_peBus;
    if (!bus || !bus->originalProcessEvent) return;

    const LONG count = ReadAcquire(&bus->callbackCount);
    for (LONG i = 0; i < count && i < 32; ++i) {
        SharedPeCallbackFn cb = bus->callbacks[i];
        if (cb && cb(obj, fn, params, bus->originalProcessEvent)) {
            return;
        }
    }
    bus->originalProcessEvent(obj, fn, params);
}

static bool AttachToSharedProcessEventBus(
    HWND hwnd,
    void* peAddr,
    HANDLE hInitMutex,
    SharedPeCallbackFn cb,
    bool* outIsHost,
    MH_STATUS* outStatus
) {
    if (!hwnd || !peAddr || !cb) return false;
    bool locked = false;
    if (hInitMutex) {
        const DWORD wr = WaitForSingleObject(hInitMutex, 15000);
        if (wr == WAIT_OBJECT_0 || wr == WAIT_ABANDONED) locked = true;
        else return false;
    }

    bool ok = false;
    bool isHost = false;
    MH_STATUS st = MH_OK;

    auto* bus = reinterpret_cast<SharedProcessEventBus*>(GetPropW(hwnd, kPeBusPropName));
    const bool validExisting = bus && IsReadableMemory(bus, sizeof(SharedProcessEventBus)) &&
        bus->magic == kPeBusMagic && bus->version == kPeBusVersion && bus->originalProcessEvent != nullptr;

    if (!validExisting) {
        bus = static_cast<SharedProcessEventBus*>(
            HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(SharedProcessEventBus))
            );
        if (bus) {
            bus->magic = kPeBusMagic;
            bus->version = kPeBusVersion;
            g_peBus = bus;

            bool hookCreated = false;
            st = MH_CreateHook(peAddr, reinterpret_cast<void*>(&SharedProcessEventDispatch),
                reinterpret_cast<void**>(&bus->originalProcessEvent));
            if (st == MH_OK) {
                hookCreated = true;
                st = MH_EnableHook(peAddr);
            }

            if (st == MH_OK && SetPropW(hwnd, kPeBusPropName, reinterpret_cast<HANDLE>(bus))) {
                isHost = true;
                ok = true;
            }
            else {
                if (hookCreated) {
                    MH_DisableHook(peAddr);
                    MH_RemoveHook(peAddr);
                }
                g_peBus = nullptr;
                HeapFree(GetProcessHeap(), 0, bus);
                bus = nullptr;
            }
        }
    }
    else {
        g_peBus = bus;
        ok = true;
    }

    if (ok && bus) {
        oProcessEvent = bus->originalProcessEvent;
        const LONG count = ReadAcquire(&bus->callbackCount);
        bool alreadyRegistered = false;
        for (LONG i = 0; i < count && i < 32; ++i) {
            if (bus->callbacks[i] == cb) {
                alreadyRegistered = true;
                break;
            }
        }
        if (!alreadyRegistered) {
            if (count >= 0 && count < 32) {
                bus->callbacks[count] = cb;
                MemoryBarrier();
                InterlockedIncrement(&bus->callbackCount);
            }
            else {
                ok = false;
            }
        }
    }

    if (locked) ReleaseMutex(hInitMutex);
    if (outIsHost) *outIsHost = isHost;
    if (outStatus) *outStatus = st;
    return ok;
}

static bool FindGameWindowAndThread(HWND* outHwnd, DWORD* outTid) {
    struct FindData { DWORD pid; HWND hwnd; DWORD tid; } data{ GetCurrentProcessId(), nullptr, 0 };
    EnumWindows([](HWND hwnd, LPARAM lParam) -> BOOL {
        auto* d = reinterpret_cast<FindData*>(lParam);
        DWORD pid = 0;
        DWORD tid = GetWindowThreadProcessId(hwnd, &pid);
        if (pid == d->pid) {
            char cls[64]{};
            if (GetClassNameA(hwnd, cls, sizeof(cls)) > 0 && std::strcmp(cls, "UnrealWindow") == 0) {
                d->hwnd = hwnd;
                d->tid = tid;
                return FALSE;
            }
        }
        return TRUE;
        }, reinterpret_cast<LPARAM>(&data));
    if (data.hwnd && data.tid != 0) {
        *outHwnd = data.hwnd;
        *outTid = data.tid;
        return true;
    }
    return false;
}

namespace AudioDetail {
    // Unreal soft object paths for both unused system narration events
    constexpr const wchar_t* kPathKoift = L"/Game/Sound/GameCom/SystemNarration/Play_vo_sys_054_welcomettkoift.Play_vo_sys_054_welcomettkoift";
    constexpr const wchar_t* kPathKoift8 = L"/Game/Sound/GameCom/SystemNarration/Play_vo_sys_055_welcomettkoift8.Play_vo_sys_055_welcomettkoift8";

    // Debounce window so rapid startup events on Character Select cannot trigger twice
    constexpr ULONGLONG kTriggerDebounceMs = 1500;
    constexpr ULONGLONG kStageDecideGuardMs = 3000;

    // Fast-path work flags checked on every ProcessEvent (1 relaxed atomic load)
    std::atomic<bool> g_hasPendingWork{ false };
    std::atomic<bool> g_pendingPreload{ false };
    std::atomic<bool> g_pendingStop{ false };
    std::atomic<int>  g_pendingPreviewChoice{ -1 };

    // Helper for matching both base C++ UFunction* and Blueprint override UFunction* by FName comparison index
    struct CachedFn {
        SDK::UFunction* fn = nullptr;
        uint32_t compIdx = 0;

        void Resolve(SDK::UClass* cls, const char* className, const char* funcName) {
            if (fn || !cls) return;
            fn = cls->GetFunction(className, funcName);
            if (fn) compIdx = GetFNameCompIdx(fn->Name);
        }

        template <size_t N>
        bool Matches(SDK::UFunction* candidate, const char(&literal)[N]) {
            if (!candidate) return false;
            if (fn && candidate == fn) return true;
            const uint32_t cIdx = GetFNameCompIdx(candidate->Name);
            if (compIdx != 0) return cIdx == compIdx;
            if (ObjNameEquals(candidate, literal)) {
                if (cIdx != 0) compIdx = cIdx;
                return true;
            }
            return false;
        }
    };

    bool g_hooksResolved = false;

    // Character Select functions
    CachedFn g_fnCharHasInAnim{};
    CachedFn g_fnCharPlayWipe{};
    CachedFn g_fnCharSelected1P{};
    CachedFn g_fnCharSelected1P2P{};
    CachedFn g_fnCharSelected2P{};
    CachedFn g_fnCharSelectedCPU{};
    CachedFn g_fnCharSetFighterInfo{};
    CachedFn g_fnCharSetCurrentName{};
    CachedFn g_fnCharSetFacePanel{};
    CachedFn g_fnCharSetGridOffset{};
    CachedFn g_fnCharCanceledDecided{};
    CachedFn g_fnCharCanceledRandom{};

    // Side Select functions (used to track Side Select entry/back-outs & preload early)
    CachedFn g_fnSideFrameIn{};
    CachedFn g_fnSideHasInAnim{};
    CachedFn g_fnSideOnDecide{};
    CachedFn g_fnSideInvokeDecide{};
    CachedFn g_fnSideInvokeSelect{};
    CachedFn g_fnSideSelectLeft{};
    CachedFn g_fnSideSelectRight{};

    // Main Menu functions (reset session state when returning to Main Menu / Mode Select)
    CachedFn g_fnMainMenuFocusReturned{};
    CachedFn g_fnMainMenuPlayInAnim{};
    CachedFn g_fnMainMenuInitMenus{};
    CachedFn g_fnMainMenuInitSelectMenus{};
    CachedFn g_fnMainMenuSelectMenus{};
    CachedFn g_fnMainMenuDecideButton{};

    // Stage Select functions (used to track Stage Select back-outs vs. confirmed stages)
    CachedFn g_fnStageSetup{};
    CachedFn g_fnStageAddPanel{};
    CachedFn g_fnStageAddPanelInfo{};
    CachedFn g_fnStageAddPanelInfoW{};
    CachedFn g_fnStageSelectPanel{};
    CachedFn g_fnStageSetSelectedId{};
    CachedFn g_fnStageDecideId{};
    CachedFn g_fnStagePlayAnimDecide{};
    CachedFn g_fnStageInvokeDecideMovie{};

    // Shared UUserWidget::Construct event
    CachedFn g_fnWidgetConstruct{};

    ULONGLONG g_lastResolveAttemptMs = 0;
    ULONGLONG g_lastTriggerMs = 0;

    // Character / Side / Stage screen flow state (Game Thread only)
    bool          g_inSideSelect = false;
    SDK::UObject* g_lastSideSelectObj = nullptr;
    int32_t       g_lastSideSelectIndex = -1;
    ULONGLONG     g_lastSideDecideMs = 0;

    bool          g_charSelectActive = false;
    SDK::UObject* g_lastCharSelectObj = nullptr;
    int32_t       g_lastCharSelectIndex = -1;

    bool          g_inStageSelect = false;
    bool          g_stageDecided = false;
    SDK::UObject* g_decidedStageWidget = nullptr;
    ULONGLONG     g_stageDecidedAtMs = 0;

    // Session tracking for Character Select <-> Side Select back-outs
    bool          g_playedInCurrentSession = false;
    bool          g_backedOutToSideSelect = false;
    bool          g_returningFromMatch = false;
    SDK::UWorld* g_sessionWorld = nullptr;

    // Cached audio assets tracked by pointer + GObjects InternalIndex for GC safety
    struct CachedAudioAsset {
        SDK::UAkAudioEvent* ptr = nullptr;
        int32_t internalIndex = -1;
        bool dataLoaded = false;
    };

    CachedAudioAsset g_assetKoift{};
    CachedAudioAsset g_assetKoift8{};
    int32_t g_lastPlayingId = 0;

    thread_local bool tl_inHook = false;

    void RefreshPendingWorkFlag() {
        const bool any = g_pendingPreload.load(std::memory_order_relaxed) ||
            g_pendingStop.load(std::memory_order_relaxed) ||
            (g_pendingPreviewChoice.load(std::memory_order_relaxed) >= 0);
        g_hasPendingWork.store(any, std::memory_order_release);
    }

    // O(1) GC-safe liveness check for a tracked UObject*
    bool IsValidLiveObject(SDK::UObject* obj, int32_t index) {
        if (!IsLikelyValidUObjectPtr(obj) || index < 0 || !g_gobjects)
            return false;
        if (index >= g_gobjects->Num())
            return false;
        if (g_gobjects->GetByIndex(index) != obj)
            return false;
        if (!IsLikelyValidUObjectPtr(obj->Class))
            return false;
        if ((static_cast<uint32_t>(obj->Flags) & kDestroyedObjFlags) != 0)
            return false;
        return true;
    }

    // Resolves the live UWorld* from a widget/actor without relying on static SDK::Offsets::GWorld
    SDK::UWorld* ResolveWorldFromObject(SDK::UObject* obj) {
        auto walkForWorld = [](SDK::UObject* start) -> SDK::UWorld* {
            SDK::UObject* cur = start;
            for (int depth = 0; depth < 8 && IsLikelyValidUObjectPtr(cur); ++depth) {
                if (IsLikelyValidUObjectPtr(cur->Class) && ObjNameEquals(cur->Class, "World"))
                    return static_cast<SDK::UWorld*>(cur);
                cur = cur->Outer;
            }
            return nullptr;
            };

        if (IsLikelyValidUObjectPtr(obj)) {
            if (SDK::UWorld* w = walkForWorld(obj))
                return w;

            if (oProcessEvent && g_fnWidgetGetOwningPlayer && g_userWidgetClass &&
                IsLikelyValidUObjectPtr(obj->Class) && obj->IsA(g_userWidgetClass)) {
                struct GetOwningPlayerParams {
                    SDK::UObject* ReturnValue;
                    uint8_t ExtraPad[0x18]{};
                } params{};
                oProcessEvent(obj, g_fnWidgetGetOwningPlayer, &params);
                if (SDK::UWorld* w = walkForWorld(params.ReturnValue))
                    return w;
            }
        }

        if (g_gobjectsMatchedStatic)
            return SDK::UWorld::GetWorld();
        return nullptr;
    }

    // Verifies the cached UAkAudioEvent* has not been swept by UE Garbage Collection
    bool IsValidCachedEvent(const CachedAudioAsset& cached) {
        if (!IsValidLiveObject(static_cast<SDK::UObject*>(cached.ptr), cached.internalIndex))
            return false;
        return g_akEventClass && cached.ptr->IsA(g_akEventClass);
    }

    void CallAkLoadData(SDK::UAkAudioEvent* akEvent) {
        if (!IsLikelyValidUObjectPtr(akEvent) || !g_fnAkLoadData || !oProcessEvent)
            return;
        uint8_t emptyParams[0x20]{};
        oProcessEvent(akEvent, g_fnAkLoadData, emptyParams);
    }

    int32_t CallKeyOnSoundFromActor(SDK::UAkAudioEvent* ev, int32_t noMultiPlayFrame, SDK::AActor* actor) {
        if (!IsLikelyValidUObjectPtr(ev) || !g_polarisSoundLibCDO || !g_fnKeyOnSoundFromActor || !oProcessEvent)
            return 0;
        struct KeyOnSoundFromActorParams {
            SDK::UAkAudioEvent* Event;
            int32_t NoMultiPlayFrame;
            uint8_t Pad_C[4];
            SDK::AActor* SrcActor;
            int32_t ReturnValue;
            uint8_t ExtraPad[0x1C]{};
        } params{};
        params.Event = ev;
        params.NoMultiPlayFrame = noMultiPlayFrame;
        params.SrcActor = actor;
        oProcessEvent(g_polarisSoundLibCDO, g_fnKeyOnSoundFromActor, &params);
        return params.ReturnValue;
    }

    void CallKeyOffSound(int32_t playSoundId, int32_t durationMs) {
        if (playSoundId <= 0 || !g_polarisSoundLibCDO || !g_fnKeyOffSound || !oProcessEvent)
            return;
        struct KeyOffSoundParams {
            int32_t PlaySoundId;
            int32_t DurationMs;
            uint8_t ExtraPad[0x18]{};
        } params{};
        params.PlaySoundId = playSoundId;
        params.DurationMs = durationMs;
        oProcessEvent(g_polarisSoundLibCDO, g_fnKeyOffSound, &params);
    }

    int32_t CallAkPostEventAtLocation(SDK::UAkAudioEvent* ev, SDK::UObject* worldContext) {
        if (!IsLikelyValidUObjectPtr(ev) || !IsLikelyValidUObjectPtr(worldContext) ||
            !g_akGameplayStaticsCDO || !g_fnAkPostEventAtLoc || !oProcessEvent)
            return 0;
        struct PostEventAtLocationParams {
            SDK::UAkAudioEvent* AkEvent;
            SDK::FVector Location;
            SDK::FRotator Orientation;
            SDK::FString EventName;
            SDK::UObject* WorldContextObject;
            int32_t ReturnValue;
            uint8_t ExtraPad[0x1C]{};
        } params{};
        params.AkEvent = ev;
        params.WorldContextObject = worldContext;
        oProcessEvent(g_akGameplayStaticsCDO, g_fnAkPostEventAtLoc, &params);
        return params.ReturnValue;
    }

    // Loads an unreferenced UAkAudioEvent on the Game Thread and loads its Wwise bank/media
    SDK::UAkAudioEvent* LoadOrGetEvent(CachedAudioAsset& slot, const wchar_t* objectPath) {
        if (!oProcessEvent)
            return nullptr;
        if (HasMissingRuntimeRefs())
            RefreshMissingRuntimeRefs();

        if (IsValidCachedEvent(slot)) {
            if (!slot.dataLoaded) {
                CallAkLoadData(slot.ptr);
                slot.dataLoaded = true;
            }
            return slot.ptr;
        }

        slot = {};

        if (!g_kismetSysLibCDO || !g_fnMakeSoftObjectPath || !g_fnConvSoftObjPathToRef || !g_fnLoadAssetBlocking)
            return nullptr;

        struct MakeSoftObjectPathParams {
            SDK::FString PathString;
            SDK::FSoftObjectPath ReturnValue;
            uint8_t ExtraPad[0x20]{};
        } makeParams{};
        makeParams.PathString = SDK::FString(objectPath);
        oProcessEvent(g_kismetSysLibCDO, g_fnMakeSoftObjectPath, &makeParams);

        struct ConvSoftObjPathParams {
            SDK::FSoftObjectPath SoftObjectPath;
            SDK::TSoftObjectPtr<SDK::UObject> ReturnValue;
            uint8_t ExtraPad[0x20]{};
        } convParams{};
        convParams.SoftObjectPath = makeParams.ReturnValue;
        oProcessEvent(g_kismetSysLibCDO, g_fnConvSoftObjPathToRef, &convParams);

        struct LoadAssetBlockingParams {
            SDK::TSoftObjectPtr<SDK::UObject> Asset;
            SDK::UObject* ReturnValue;
            uint8_t ExtraPad[0x20]{};
        } loadParams{};
        loadParams.Asset = convParams.ReturnValue;
        oProcessEvent(g_kismetSysLibCDO, g_fnLoadAssetBlocking, &loadParams);

        SDK::UObject* loaded = loadParams.ReturnValue;
        if (!IsLikelyValidUObjectPtr(loaded))
            return nullptr;

        if (!g_akEventClass || !loaded->IsA(g_akEventClass))
            return nullptr;

        auto* akEvent = static_cast<SDK::UAkAudioEvent*>(loaded);
        CallAkLoadData(akEvent);

        slot.ptr = akEvent;
        slot.internalIndex = akEvent->Index;
        slot.dataLoaded = true;

        return akEvent;
    }

    // Finds a live non-CDO actor on the Character Select screen for Tier-2 playback fallback
    SDK::AActor* FindFallbackSceneActor() {
        if (!g_gobjects)
            return nullptr;

        SDK::UClass* camClass = g_charSelectCamClass;
        SDK::UClass* posClass = g_soundPosActorClass;
        SDK::AActor* soundPosActor = nullptr;

        const int32_t count = g_gobjects->Num();
        for (int32_t i = 0; i < count; ++i) {
            SDK::UObject* obj = g_gobjects->GetByIndex(i);
            if (!IsLikelyValidUObjectPtr(obj) || !IsLikelyValidUObjectPtr(obj->Class) || obj->IsDefaultObject())
                continue;
            if ((static_cast<uint32_t>(obj->Flags) & kDestroyedObjFlags) != 0)
                continue;

            if (camClass && obj->IsA(camClass))
                return static_cast<SDK::AActor*>(obj);

            if (!soundPosActor && posClass && obj->IsA(posClass))
                soundPosActor = static_cast<SDK::AActor*>(obj);
        }
        return soundPosActor;
    }

    void StopCurrentAudioGameThread() {
        if (g_lastPlayingId > 0) {
            CallKeyOffSound(g_lastPlayingId, 80);
            g_lastPlayingId = 0;
        }
    }

    AudioChoice ResolveConcreteChoice(AudioChoice choice) {
        if (choice != AudioChoice::Random)
            return choice;

        static thread_local std::mt19937 rng{ std::random_device{}() };
        std::uniform_int_distribution<int> dist(0, 1);
        return dist(rng) == 0 ? AudioChoice::Koift : AudioChoice::Koift8;
    }

    // Executes 3-tier Wwise playback strictly on the UE Game Thread
    void PlayAudioGameThread(AudioChoice requestedChoice, bool stopPrevious) {
        const AudioChoice concrete = ResolveConcreteChoice(requestedChoice);
        const bool isKoift8 = (concrete == AudioChoice::Koift8);

        SDK::UAkAudioEvent* ev = isKoift8
            ? LoadOrGetEvent(g_assetKoift8, kPathKoift8)
            : LoadOrGetEvent(g_assetKoift, kPathKoift);

        if (!ev)
            return;

        if (stopPrevious)
            StopCurrentAudioGameThread();

        int32_t playingId = 0;

        // Tier 1: Polaris native 2D system sound wrapper (null actor)
        playingId = CallKeyOnSoundFromActor(ev, 0, nullptr);
        if (playingId <= 0) {
            // Tier 2: Polaris native wrapper with a live Character Select / SoundPosition actor
            SDK::AActor* actor = FindFallbackSceneActor();
            if (actor)
                playingId = CallKeyOnSoundFromActor(ev, 0, actor);
        }

        if (playingId <= 0) {
            // Tier 3: Direct Wwise PostEventAtLocation using a live UWorld as WorldContextObject
            SDK::UObject* worldHint = IsValidLiveObject(g_lastCharSelectObj, g_lastCharSelectIndex)
                ? g_lastCharSelectObj
                : static_cast<SDK::UObject*>(FindFallbackSceneActor());
            SDK::UWorld* world = ResolveWorldFromObject(worldHint);
            if (world) {
                playingId = CallAkPostEventAtLocation(ev, world);
            }
        }

        g_lastPlayingId = playingId;
    }

    // Resolves and caches all required UClass* and UFunction* metadata once on Game Thread
    void TryResolveHookFunctions(ULONGLONG nowMs) {
        if (g_hooksResolved)
            return;

        // Rate-limit resolution attempts while the game is still booting
        if (nowMs - g_lastResolveAttemptMs < 1000)
            return;
        g_lastResolveAttemptMs = nowMs;

        RefreshMissingRuntimeRefs();

        if (g_gobjectsMatchedStatic) {
            if (!g_charSelectClass)  g_charSelectClass = SDK::UPolarisUMGCharSelect::StaticClass();
            if (!g_sideSelectClass)  g_sideSelectClass = SDK::UPolarisUMGSideSelect::StaticClass();
            if (!g_stageSelectClass) g_stageSelectClass = SDK::UPolarisUMGStageSelect::StaticClass();
            if (!g_mainMenuClass)    g_mainMenuClass = SDK::UPolarisUMGMainMenu::StaticClass();
            if (!g_userWidgetClass)  g_userWidgetClass = SDK::UUserWidget::StaticClass();
            if (!g_akEventClass)     g_akEventClass = SDK::UAkAudioEvent::StaticClass();
        }

        if (!g_charSelectClass || !g_sideSelectClass || !g_stageSelectClass || !g_mainMenuClass || !g_userWidgetClass)
            return;

        if (g_gobjectsMatchedStatic) {
            g_fnCharHasInAnim.Resolve(g_charSelectClass, "PolarisUMGCharSelect", "HasInAnimationFinished");
            g_fnCharPlayWipe.Resolve(g_charSelectClass, "PolarisUMGCharSelect", "PlayWipeAnimation");
            g_fnCharSelected1P.Resolve(g_charSelectClass, "PolarisUMGCharSelect", "OnSelected1P");
            g_fnCharSelected1P2P.Resolve(g_charSelectClass, "PolarisUMGCharSelect", "OnSelected1P2P");
            g_fnCharSelected2P.Resolve(g_charSelectClass, "PolarisUMGCharSelect", "OnSelected2P");
            g_fnCharSelectedCPU.Resolve(g_charSelectClass, "PolarisUMGCharSelect", "OnSelectedCPU");
            g_fnCharSetFighterInfo.Resolve(g_charSelectClass, "PolarisUMGCharSelect", "OnSetCurrentFighterInfo");
            g_fnCharSetCurrentName.Resolve(g_charSelectClass, "PolarisUMGCharSelect", "OnSetCurrentName");
            g_fnCharSetFacePanel.Resolve(g_charSelectClass, "PolarisUMGCharSelect", "OnSetFacePanel");
            g_fnCharSetGridOffset.Resolve(g_charSelectClass, "PolarisUMGCharSelect", "SetGridPanelOffset");
            g_fnCharCanceledDecided.Resolve(g_charSelectClass, "PolarisUMGCharSelect", "OnCanceledDecidedCharacter");
            g_fnCharCanceledRandom.Resolve(g_charSelectClass, "PolarisUMGCharSelect", "OnCanceledDecidedRandom");

            g_fnSideFrameIn.Resolve(g_sideSelectClass, "PolarisUMGSideSelect", "FrameIn");
            g_fnSideHasInAnim.Resolve(g_sideSelectClass, "PolarisUMGSideSelect", "HasInAnimationFinished");
            g_fnSideOnDecide.Resolve(g_sideSelectClass, "PolarisUMGSideSelect", "OnDecide");
            g_fnSideInvokeDecide.Resolve(g_sideSelectClass, "PolarisUMGSideSelect", "InvokeDecideCallback");
            g_fnSideInvokeSelect.Resolve(g_sideSelectClass, "PolarisUMGSideSelect", "InvokeSelectCallback");
            g_fnSideSelectLeft.Resolve(g_sideSelectClass, "PolarisUMGSideSelect", "OnSelectLeftSide");
            g_fnSideSelectRight.Resolve(g_sideSelectClass, "PolarisUMGSideSelect", "OnSelectRightSide");

            g_fnMainMenuFocusReturned.Resolve(g_mainMenuClass, "PolarisUMGMainMenu", "OnFocusReturned");
            g_fnMainMenuPlayInAnim.Resolve(g_mainMenuClass, "PolarisUMGMainMenu", "OnPlayInAnimation");
            g_fnMainMenuInitMenus.Resolve(g_mainMenuClass, "PolarisUMGMainMenu", "OnInitMenus");
            g_fnMainMenuInitSelectMenus.Resolve(g_mainMenuClass, "PolarisUMGMainMenu", "OnInitSelectMenus");
            g_fnMainMenuSelectMenus.Resolve(g_mainMenuClass, "PolarisUMGMainMenu", "OnSelectMenus");
            g_fnMainMenuDecideButton.Resolve(g_mainMenuClass, "PolarisUMGMainMenu", "OnDecideMenuButton");

            g_fnStageSetup.Resolve(g_stageSelectClass, "PolarisUMGStageSelect", "Setup");
            g_fnStageAddPanel.Resolve(g_stageSelectClass, "PolarisUMGStageSelect", "AddPanel");
            g_fnStageAddPanelInfo.Resolve(g_stageSelectClass, "PolarisUMGStageSelect", "AddPanelInfo");
            g_fnStageAddPanelInfoW.Resolve(g_stageSelectClass, "PolarisUMGStageSelect", "AddPanelInfoW");
            g_fnStageSelectPanel.Resolve(g_stageSelectClass, "PolarisUMGStageSelect", "SelectPanel");
            g_fnStageSetSelectedId.Resolve(g_stageSelectClass, "PolarisUMGStageSelect", "_SetSelectedStageID");
            g_fnStageDecideId.Resolve(g_stageSelectClass, "PolarisUMGStageSelect", "_DecideSelectedStageID");
            g_fnStagePlayAnimDecide.Resolve(g_stageSelectClass, "PolarisUMGStageSelect", "PlayAnimDecide");
            g_fnStageInvokeDecideMovie.Resolve(g_stageSelectClass, "PolarisUMGStageSelect", "InvokeDecideMovieCallback");

            g_fnWidgetConstruct.Resolve(g_userWidgetClass, "UserWidget", "Construct");
        }

        g_hooksResolved = true;
    }

    void ResetScreenFlowState() {
        g_inSideSelect = false;
        g_lastSideSelectObj = nullptr;
        g_lastSideSelectIndex = -1;
        g_lastSideDecideMs = 0;
        g_charSelectActive = false;
        g_lastCharSelectObj = nullptr;
        g_lastCharSelectIndex = -1;
        g_inStageSelect = false;
        g_stageDecided = false;
        g_decidedStageWidget = nullptr;
        g_playedInCurrentSession = false;
        g_backedOutToSideSelect = false;
        g_returningFromMatch = false;
        g_sessionWorld = nullptr;
    }

    bool IsSameActiveSession(SDK::UWorld* currentWorld) {
        if (!g_playedInCurrentSession || g_stageDecided)
            return false;
        if (g_sessionWorld != nullptr && currentWorld != nullptr && currentWorld != g_sessionWorld)
            return false;
        return true;
    }

    void ScheduleEarlyPreloadIfEnabled() {
        if (!g_modEnabled.load(std::memory_order_acquire))
            return;
        g_pendingPreload.store(true, std::memory_order_release);
        RefreshPendingWorkFlag();
    }

    // Plays the configured announcer audio immediately when Character Select loads
    void TriggerCharSelectAudio(ULONGLONG nowMs) {
        if (!g_modEnabled.load(std::memory_order_acquire))
            return;

        if (nowMs - g_lastTriggerMs < kTriggerDebounceMs)
            return;

        g_lastTriggerMs = nowMs;
        AnnouncerConfig cfg = GetConfigSnapshot();
        PlayAudioGameThread(cfg.audioChoice, cfg.stopPreviousOnRetrigger);
    }

    // Handles entering Side Select (fresh from menu vs. backing out from Character Select)
    void HandleSideSelectEntered(SDK::UObject* sideSelectObj) {
        if (g_inSideSelect &&
            sideSelectObj == g_lastSideSelectObj &&
            IsValidLiveObject(g_lastSideSelectObj, g_lastSideSelectIndex)) {
            return;
        }

        SDK::UWorld* currentWorld = ResolveWorldFromObject(sideSelectObj);
        if (IsSameActiveSession(currentWorld)) {
            g_backedOutToSideSelect = true;
            g_charSelectActive = false;
            g_inStageSelect = false;
            g_inSideSelect = true;
            g_lastSideSelectObj = sideSelectObj;
            g_lastSideSelectIndex = sideSelectObj->Index;
        }
        else {
            const bool returningFromMatch = g_returningFromMatch;
            ResetScreenFlowState();
            g_returningFromMatch = returningFromMatch;
            g_inSideSelect = true;
            g_lastSideSelectObj = sideSelectObj;
            g_lastSideSelectIndex = sideSelectObj->Index;
        }

        // Allow immediate replay if the player confirms a side quickly after returning
        g_lastTriggerMs = 0;
        ScheduleEarlyPreloadIfEnabled();
    }

    // Handles confirming a side on Side Select (including fast confirm if Side Select entry was missed)
    void HandleSideSelectDecided(ULONGLONG nowMs) {
        SDK::UObject* worldHint = IsValidLiveObject(g_lastCharSelectObj, g_lastCharSelectIndex)
            ? g_lastCharSelectObj
            : (IsValidLiveObject(g_lastSideSelectObj, g_lastSideSelectIndex) ? g_lastSideSelectObj : nullptr);
        const bool missedSideEntry =
            !g_inSideSelect &&
            g_charSelectActive &&
            (nowMs - g_lastSideDecideMs >= 1000) &&
            IsSameActiveSession(ResolveWorldFromObject(worldHint));

        if (missedSideEntry) {
            g_backedOutToSideSelect = true;
            g_charSelectActive = false;
            g_inStageSelect = false;
            g_lastTriggerMs = 0;
        }

        g_inSideSelect = false;
        g_lastSideSelectObj = nullptr;
        g_lastSideSelectIndex = -1;
        g_lastSideDecideMs = nowMs;
    }

    // Evaluates whether a Character Select event represents a fresh entry vs. a Stage/Side Select back-out
    void HandleCharSelectEntered(SDK::UObject* charSelectObj, ULONGLONG nowMs) {
        if (g_inSideSelect) {
            if (IsValidLiveObject(g_lastSideSelectObj, g_lastSideSelectIndex))
                return;

            // Previous Side Select widget is gone (e.g., player backed out of another mode)
            g_inSideSelect = false;
            g_lastSideSelectObj = nullptr;
            g_lastSideSelectIndex = -1;
        }

        // Ignore lingering events on the previous CharSelect widget right after confirming a stage
        if (g_stageDecided && charSelectObj == g_lastCharSelectObj && (nowMs - g_stageDecidedAtMs < kStageDecideGuardMs))
            return;

        // Player backed out of Stage Select without confirming a stage
        if (g_inStageSelect && !g_stageDecided) {
            g_inStageSelect = false;
            g_returningFromMatch = false;
            g_charSelectActive = true;
            g_playedInCurrentSession = true;
            if (SDK::UWorld* w = ResolveWorldFromObject(charSelectObj)) g_sessionWorld = w;
            g_lastCharSelectObj = charSelectObj;
            g_lastCharSelectIndex = charSelectObj->Index;

            AnnouncerConfig cfg = GetConfigSnapshot();
            if (cfg.replayOnStageSelectBackout)
                TriggerCharSelectAudio(nowMs);
            return;
        }

        SDK::UWorld* currentWorld = ResolveWorldFromObject(charSelectObj);
        const bool sameSession = IsSameActiveSession(currentWorld);

        // Player backed out of Character Select to Side Select and re-entered Character Select
        if (g_backedOutToSideSelect) {
            g_backedOutToSideSelect = false;
            if (sameSession) {
                g_inStageSelect = false;
                g_returningFromMatch = false;
                g_charSelectActive = true;
                g_playedInCurrentSession = true;
                if (currentWorld) g_sessionWorld = currentWorld;
                g_lastCharSelectObj = charSelectObj;
                g_lastCharSelectIndex = charSelectObj->Index;

                AnnouncerConfig cfg = GetConfigSnapshot();
                if (cfg.replayOnSideSelectBackout)
                    TriggerCharSelectAudio(nowMs);
                return;
            }
        }

        // Already triggered during this Character Select session (guards against stale + recreated widgets
        // or missed Side Select back-out events when Replay on Side Select Back-Out is disabled)
        if (sameSession) {
            g_charSelectActive = true;
            g_lastCharSelectObj = charSelectObj;
            g_lastCharSelectIndex = charSelectObj->Index;
            return;
        }

        // Already triggered during this Character Select visit
        if (g_charSelectActive &&
            charSelectObj == g_lastCharSelectObj &&
            IsValidLiveObject(g_lastCharSelectObj, g_lastCharSelectIndex)) {
            return;
        }

        const bool wasReturningFromMatch = g_returningFromMatch;

        // Entry into Character Select (fresh from menu, or returning via Pause / Post-Match)
        g_charSelectActive = true;
        g_playedInCurrentSession = true;
        g_backedOutToSideSelect = false;
        g_returningFromMatch = false;
        g_sessionWorld = currentWorld;
        g_inStageSelect = false;
        g_stageDecided = false;
        g_decidedStageWidget = nullptr;
        g_lastCharSelectObj = charSelectObj;
        g_lastCharSelectIndex = charSelectObj->Index;

        if (wasReturningFromMatch) {
            AnnouncerConfig cfg = GetConfigSnapshot();
            if (!cfg.replayOnReturnFromMatch)
                return;
        }

        TriggerCharSelectAudio(nowMs);
    }

    void ProcessPendingGameThreadWork() {
        if (g_pendingStop.exchange(false, std::memory_order_acq_rel)) {
            StopCurrentAudioGameThread();
        }

        if (g_pendingPreload.exchange(false, std::memory_order_acq_rel)) {
            LoadOrGetEvent(g_assetKoift, kPathKoift);
            LoadOrGetEvent(g_assetKoift8, kPathKoift8);
        }

        const int previewChoice = g_pendingPreviewChoice.exchange(-1, std::memory_order_acq_rel);
        if (previewChoice >= 0) {
            AnnouncerConfig cfg = GetConfigSnapshot();
            PlayAudioGameThread(static_cast<AudioChoice>(previewChoice), cfg.stopPreviousOnRetrigger);
        }

        RefreshPendingWorkFlag();
    }

    bool IsNonNegativeParamId(void* params) {
        if (!params || !IsReadableMemory(params, sizeof(int32_t)))
            return true;
        return *reinterpret_cast<const int32_t*>(params) >= 0;
    }

    void MarkStageSelectEntered(SDK::UObject* stageSelectObj) {
        const ULONGLONG nowMs = GetTickCount64();
        const bool isLingeringDecidedStage =
            g_stageDecided &&
            (stageSelectObj == g_decidedStageWidget) &&
            (nowMs - g_stageDecidedAtMs < kStageDecideGuardMs);

        if (!g_inSideSelect && !isLingeringDecidedStage) {
            g_inStageSelect = true;
            g_stageDecided = false;
            g_lastTriggerMs = 0;
        }
    }

    bool OnProcessEventBody(SDK::UObject* object, SDK::UFunction* function, void* params) {
        if (!g_hooksResolved)
            TryResolveHookFunctions(GetTickCount64());

        if (g_hooksResolved && function && object && IsLikelyValidUObjectPtr(object->Class)) {
            // 1. Widget Construct events (low frequency: Main Menu reset, early preload, Stage Select entry)
            if (g_fnWidgetConstruct.Matches(function, "Construct")) {
                if (object->IsA(g_mainMenuClass)) {
                    ResetScreenFlowState();
                }
                else if (object->IsA(g_charSelectClass)) {
                    ScheduleEarlyPreloadIfEnabled();
                }
                else if (object->IsA(g_stageSelectClass)) {
                    MarkStageSelectEntered(object);
                }
            }
            // 1b. Main Menu focus/return events (ensures returning to Main Menu / Mode Select always resets session)
            else if (g_fnMainMenuFocusReturned.Matches(function, "OnFocusReturned") ||
                g_fnMainMenuPlayInAnim.Matches(function, "OnPlayInAnimation") ||
                g_fnMainMenuInitMenus.Matches(function, "OnInitMenus") ||
                g_fnMainMenuInitSelectMenus.Matches(function, "OnInitSelectMenus") ||
                g_fnMainMenuSelectMenus.Matches(function, "OnSelectMenus") ||
                g_fnMainMenuDecideButton.Matches(function, "OnDecideMenuButton")) {
                if (object->IsA(g_mainMenuClass))
                    ResetScreenFlowState();
            }
            // 2. Side Select InvokeDecideCallback (ignored on Stage Select because cancel can invoke it)
            else if (g_fnSideInvokeDecide.Matches(function, "InvokeDecideCallback")) {
                if (object->IsA(g_sideSelectClass) && IsNonNegativeParamId(params)) {
                    HandleSideSelectDecided(GetTickCount64());
                }
            }
            // 2b. Shared HasInAnimationFinished (used by both Side Select and Character Select)
            else if (g_fnCharHasInAnim.Matches(function, "HasInAnimationFinished") ||
                g_fnSideHasInAnim.Matches(function, "HasInAnimationFinished")) {
                if (object->IsA(g_sideSelectClass)) {
                    if (g_charSelectActive)
                        HandleSideSelectEntered(object);
                }
                else if (object->IsA(g_charSelectClass)) {
                    HandleCharSelectEntered(object, GetTickCount64());
                }
            }
            // 2c. Side Select events (tracks fresh entry vs. Character Select -> Side Select back-outs)
            else if (g_fnSideFrameIn.Matches(function, "FrameIn")) {
                if (object->IsA(g_sideSelectClass))
                    HandleSideSelectEntered(object);
            }
            else if (g_fnSideSelectLeft.Matches(function, "OnSelectLeftSide") ||
                g_fnSideSelectRight.Matches(function, "OnSelectRightSide") ||
                g_fnSideInvokeSelect.Matches(function, "InvokeSelectCallback")) {
                if (g_charSelectActive && object->IsA(g_sideSelectClass))
                    HandleSideSelectEntered(object);
            }
            else if (g_fnSideOnDecide.Matches(function, "OnDecide")) {
                if (object->IsA(g_sideSelectClass))
                    HandleSideSelectDecided(GetTickCount64());
            }
            // 3. Stage Select events (distinguish Stage Select back-out vs. stage confirmed -> match)
            else if (g_fnStageDecideId.Matches(function, "_DecideSelectedStageID") ||
                g_fnStagePlayAnimDecide.Matches(function, "PlayAnimDecide") ||
                g_fnStageInvokeDecideMovie.Matches(function, "InvokeDecideMovieCallback")) {
                const bool isMovieCb = g_fnStageInvokeDecideMovie.Matches(function, "InvokeDecideMovieCallback");
                if (object->IsA(g_stageSelectClass) && (isMovieCb || IsNonNegativeParamId(params))) {
                    g_stageDecided = true;
                    g_returningFromMatch = true;
                    g_inStageSelect = false;
                    g_charSelectActive = false;
                    g_playedInCurrentSession = false;
                    g_backedOutToSideSelect = false;
                    g_sessionWorld = nullptr;
                    g_decidedStageWidget = object;
                    g_stageDecidedAtMs = GetTickCount64();
                }
            }
            else if (g_fnStageSetup.Matches(function, "Setup") ||
                g_fnStageAddPanel.Matches(function, "AddPanel") ||
                g_fnStageAddPanelInfo.Matches(function, "AddPanelInfo") ||
                g_fnStageAddPanelInfoW.Matches(function, "AddPanelInfoW") ||
                g_fnStageSelectPanel.Matches(function, "SelectPanel") ||
                g_fnStageSetSelectedId.Matches(function, "_SetSelectedStageID")) {
                if (object->IsA(g_stageSelectClass)) {
                    MarkStageSelectEntered(object);
                }
            }
            // 4. Character Select early preload events
            else if (g_fnCharSetFacePanel.Matches(function, "OnSetFacePanel") ||
                g_fnCharSetGridOffset.Matches(function, "SetGridPanelOffset")) {
                if (object->IsA(g_charSelectClass))
                    ScheduleEarlyPreloadIfEnabled();
            }
            // 5. Character Select active / intro events (works in PvP, VS CPU, Practice, etc.)
            else if (g_fnCharCanceledDecided.Matches(function, "OnCanceledDecidedCharacter") ||
                g_fnCharCanceledRandom.Matches(function, "OnCanceledDecidedRandom")) {
                if (object->IsA(g_charSelectClass)) {
                    if (g_stageDecided && object == g_lastCharSelectObj) {
                        // A Stage Select cancel was misread as confirmed; restore the active session
                        g_stageDecided = false;
                        g_returningFromMatch = false;
                        g_inStageSelect = true;
                        g_playedInCurrentSession = true;
                        if (SDK::UWorld* w = ResolveWorldFromObject(object)) g_sessionWorld = w;
                    }
                    if (g_inStageSelect && !g_stageDecided)
                        HandleCharSelectEntered(object, GetTickCount64());
                }
            }
            else if (g_fnCharPlayWipe.Matches(function, "PlayWipeAnimation") ||
                g_fnCharSelected1P.Matches(function, "OnSelected1P") ||
                g_fnCharSelected1P2P.Matches(function, "OnSelected1P2P") ||
                g_fnCharSelected2P.Matches(function, "OnSelected2P") ||
                g_fnCharSelectedCPU.Matches(function, "OnSelectedCPU") ||
                g_fnCharSetFighterInfo.Matches(function, "OnSetCurrentFighterInfo") ||
                g_fnCharSetCurrentName.Matches(function, "OnSetCurrentName")) {
                if (object->IsA(g_charSelectClass))
                    HandleCharSelectEntered(object, GetTickCount64());
            }
        }

        if (g_hasPendingWork.load(std::memory_order_acquire)) {
            ProcessPendingGameThreadWork();
        }

        return false; // Never suppress UE5 ProcessEvent
    }

    bool OnProcessEventSEH(SDK::UObject* object, SDK::UFunction* function, void* params) {
        __try {
            return OnProcessEventBody(object, function, params);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }
}

static bool __fastcall OnWelcomeAnnouncerProcessEvent(SDK::UObject* object, SDK::UFunction* function, void* params, ProcessEventFn /*origPE*/) {
    if (g_shuttingDown.load(std::memory_order_relaxed) || AudioDetail::tl_inHook) {
        return false;
    }

    const DWORD curTid = GetCurrentThreadId();
    const DWORD expectedTid = g_gameThreadId.load(std::memory_order_relaxed);
    if (expectedTid == 0 || curTid != expectedTid) {
        return false;
    }

    if (!g_peGameThreadSeen.load(std::memory_order_relaxed)) {
        g_peGameThreadSeen.store(true, std::memory_order_release);
    }

    AudioDetail::tl_inHook = true;
    const bool suppress = AudioDetail::OnProcessEventSEH(object, function, params);
    AudioDetail::tl_inHook = false;
    return suppress;
}

static void RequestPreviewPlay(AudioChoice choice) {
    if (!g_peGameThreadSeen.load(std::memory_order_acquire)) {
        TriggerProcessEventRecoveryAsync();
    }
    AudioDetail::g_pendingPreviewChoice.store(static_cast<int>(choice), std::memory_order_release);
    AudioDetail::RefreshPendingWorkFlag();
}

static void RequestStopAudio() {
    if (!g_peGameThreadSeen.load(std::memory_order_acquire)) {
        TriggerProcessEventRecoveryAsync();
    }
    AudioDetail::g_pendingStop.store(true, std::memory_order_release);
    AudioDetail::RefreshPendingWorkFlag();
}

// ------------------------- DirectX 12 + ImGui -------------------------

struct SrvHeapAllocator {
    ID3D12DescriptorHeap* heap = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE cpuStart{};
    D3D12_GPU_DESCRIPTOR_HANDLE gpuStart{};
    UINT incSize = 0;
    UINT capacity = 0;
    std::vector<UINT> freeIndices;
    std::vector<uint8_t> allocated;

    void Create(ID3D12Device* device, ID3D12DescriptorHeap* srvHeap, UINT cap) {
        heap = srvHeap;
        cpuStart = heap->GetCPUDescriptorHandleForHeapStart();
        gpuStart = heap->GetGPUDescriptorHandleForHeapStart();
        incSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        capacity = cap;
        freeIndices.clear();
        freeIndices.reserve(cap);
        allocated.assign(cap, 0);
        for (UINT i = cap; i > 0; --i) freeIndices.push_back(i - 1);
    }

    void Alloc(D3D12_CPU_DESCRIPTOR_HANDLE* outCpu, D3D12_GPU_DESCRIPTOR_HANDLE* outGpu) {
        if (!outCpu || !outGpu) return;
        if (freeIndices.empty()) {
            outCpu->ptr = 0;
            outGpu->ptr = 0;
            return;
        }
        const UINT idx = freeIndices.back();
        freeIndices.pop_back();
        if (idx < allocated.size()) allocated[idx] = 1;
        outCpu->ptr = cpuStart.ptr + static_cast<SIZE_T>(idx) * incSize;
        outGpu->ptr = gpuStart.ptr + static_cast<UINT64>(idx) * incSize;
    }

    void Free(D3D12_CPU_DESCRIPTOR_HANDLE cpu) {
        if (incSize == 0 || capacity == 0 || cpu.ptr < cpuStart.ptr) return;
        const SIZE_T diff = cpu.ptr - cpuStart.ptr;
        if ((diff % incSize) != 0) return;
        const SIZE_T idx = diff / incSize;
        if (idx >= capacity || !allocated[idx]) return;
        allocated[idx] = 0;
        freeIndices.push_back(static_cast<UINT>(idx));
    }
};

struct FrameContext {
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12Resource* renderTarget = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle{};
    UINT64 fenceValue = 0;
};

using PresentFn = HRESULT(__stdcall*)(IDXGISwapChain3*, UINT, UINT);
using ResizeBuffersFn = HRESULT(__stdcall*)(IDXGISwapChain3*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using ExecuteCommandListsFn = void(__stdcall*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);

static PresentFn oPresent = nullptr;
static ResizeBuffersFn oResizeBuffers = nullptr;
static ExecuteCommandListsFn oExecuteCommandLists = nullptr;
static std::atomic<WNDPROC> g_origWndProc{ nullptr };

// Lock order invariant: always acquire g_dxMutex BEFORE g_imguiMutex if both are needed.
static std::recursive_mutex g_dxMutex;
static std::recursive_mutex g_imguiMutex;
static std::atomic<bool> g_imguiWantTextInput{ false };
static std::atomic<ID3D12Device*> g_device{ nullptr };
static std::atomic<ID3D12CommandQueue*> g_commandQueue{ nullptr };
static IDXGISwapChain* g_swapChain = nullptr;
static DXGI_FORMAT g_rtvFormat = DXGI_FORMAT_UNKNOWN;
static UINT g_numFramesInFlight = 0;
static ID3D12DescriptorHeap* g_rtvHeap = nullptr;
static ID3D12DescriptorHeap* g_srvHeap = nullptr;
static ID3D12GraphicsCommandList* g_cmdList = nullptr;
static ID3D12Fence* g_fence = nullptr;
static HANDLE g_fenceEvent = nullptr;
static UINT64 g_fenceValue = 0;
static SrvHeapAllocator g_srvAllocator;
static std::vector<FrameContext> g_frames;
static HWND g_hwnd = nullptr;
static std::atomic<bool> g_imguiReady{ false };
static bool g_recreateTargets = false;
static bool g_reinitImGui = false;
static int g_imguiInitTries = 0;
static std::string g_pendingShellUrl;

static void WaitForGpuIdle() {
    ID3D12CommandQueue* queue = g_commandQueue.load(std::memory_order_acquire);
    if (!queue || !g_fence || !g_fenceEvent) return;
    if (g_fence->GetCompletedValue() == UINT64_MAX) return; // Device removed
    const UINT64 target = ++g_fenceValue;
    if (SUCCEEDED(queue->Signal(g_fence, target))) {
        const UINT64 completed = g_fence->GetCompletedValue();
        if (completed != UINT64_MAX && completed < target) {
            if (SUCCEEDED(g_fence->SetEventOnCompletion(target, g_fenceEvent))) {
                WaitForSingleObject(g_fenceEvent, 2000);
            }
        }
    }
}

static void ReleaseRenderTargets() {
    for (auto& f : g_frames) {
        if (f.renderTarget) {
            f.renderTarget->Release();
            f.renderTarget = nullptr;
        }
    }
}

static void CleanupPartialImGuiInit() {
    ReleaseRenderTargets();
    for (auto& f : g_frames) {
        if (f.allocator) {
            f.allocator->Release();
            f.allocator = nullptr;
        }
    }
    g_frames.clear();
    if (g_cmdList) { g_cmdList->Release();    g_cmdList = nullptr; }
    if (g_rtvHeap) { g_rtvHeap->Release();    g_rtvHeap = nullptr; }
    if (g_fence) { g_fence->Release();      g_fence = nullptr; }
    if (g_fenceEvent) { CloseHandle(g_fenceEvent); g_fenceEvent = nullptr; }
    if (g_srvHeap) { g_srvHeap->Release();    g_srvHeap = nullptr; }
    g_fenceValue = 0;
}

static void ShutdownImGuiDX12() {
    std::lock_guard<std::recursive_mutex> imguiLock(g_imguiMutex);
    if (g_imguiReady.exchange(false, std::memory_order_acq_rel)) {
        ImGui_ImplDX12_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
    }
    CleanupPartialImGuiInit();
    g_swapChain = nullptr;
    g_rtvFormat = DXGI_FORMAT_UNKNOWN;
    g_numFramesInFlight = 0;
    g_recreateTargets = false;
    g_reinitImGui = false;
    g_imguiWantTextInput.store(false, std::memory_order_relaxed);
}

static bool CreateRenderTargets(IDXGISwapChain3* swapChain) {
    ID3D12Device* dev = g_device.load(std::memory_order_acquire);
    if (!dev || !swapChain) return false;

    DXGI_SWAP_CHAIN_DESC sd{};
    if (FAILED(swapChain->GetDesc(&sd)) || sd.BufferCount == 0) return false;
    const UINT count = sd.BufferCount;

    ReleaseRenderTargets();

    if (g_frames.size() != count || !g_rtvHeap) {
        for (auto& f : g_frames) {
            if (f.allocator) {
                f.allocator->Release();
                f.allocator = nullptr;
            }
        }
        g_frames.clear();
        if (g_rtvHeap) {
            g_rtvHeap->Release();
            g_rtvHeap = nullptr;
        }

        D3D12_DESCRIPTOR_HEAP_DESC rtvDesc{};
        rtvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        rtvDesc.NumDescriptors = count;
        rtvDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        if (FAILED(dev->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&g_rtvHeap))) || !g_rtvHeap) {
            return false;
        }

        g_frames.resize(count);
        for (UINT i = 0; i < count; ++i) {
            if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_frames[i].allocator))) ||
                !g_frames[i].allocator) {
                ReleaseRenderTargets();
                for (auto& f : g_frames) {
                    if (f.allocator) { f.allocator->Release(); f.allocator = nullptr; }
                }
                g_frames.clear();
                g_rtvHeap->Release();
                g_rtvHeap = nullptr;
                return false;
            }
        }
    }

    const UINT rtvStep = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle = g_rtvHeap->GetCPUDescriptorHandleForHeapStart();
    for (UINT i = 0; i < count; ++i) {
        g_frames[i].rtvHandle = rtvHandle;
        if (FAILED(swapChain->GetBuffer(i, IID_PPV_ARGS(&g_frames[i].renderTarget))) || !g_frames[i].renderTarget) {
            ReleaseRenderTargets();
            return false;
        }
        dev->CreateRenderTargetView(g_frames[i].renderTarget, nullptr, rtvHandle);
        rtvHandle.ptr += rtvStep;
    }

    g_recreateTargets = false;
    return true;
}

static inline bool AnyOverlayUiOpen() {
    return g_menuOpen.load(std::memory_order_relaxed) ||
        g_firstTimeSetupOpen.load(std::memory_order_relaxed) ||
        g_updatePopupOpen.load(std::memory_order_relaxed);
}

static inline uint8_t MouseMsgButtonMask(UINT msg, WPARAM wParam, bool* outIsDown, bool* outIsUp) {
    *outIsDown = false;
    *outIsUp = false;
    switch (msg) {
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: *outIsDown = true; return 1u << 0;
    case WM_LBUTTONUP:                          *outIsUp = true; return 1u << 0;
    case WM_RBUTTONDOWN: case WM_RBUTTONDBLCLK: *outIsDown = true; return 1u << 1;
    case WM_RBUTTONUP:                          *outIsUp = true; return 1u << 1;
    case WM_MBUTTONDOWN: case WM_MBUTTONDBLCLK: *outIsDown = true; return 1u << 2;
    case WM_MBUTTONUP:                          *outIsUp = true; return 1u << 2;
    case WM_XBUTTONDOWN: case WM_XBUTTONDBLCLK:
        *outIsDown = true;
        return (GET_XBUTTON_WPARAM(wParam) == XBUTTON2) ? (1u << 4) : (1u << 3);
    case WM_XBUTTONUP:
        *outIsUp = true;
        return (GET_XBUTTON_WPARAM(wParam) == XBUTTON2) ? (1u << 4) : (1u << 3);
    default:
        return 0;
    }
}

static LRESULT CALLBACK hkWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    static bool s_swallowedKey[256]{};
    static uint8_t s_swallowedMouseBtn = 0;

    if (msg == WM_CLOSE || msg == WM_DESTROY) {
        g_shuttingDown.store(true, std::memory_order_release);
        FlushPendingConfigSync();
    }
    else if (msg == WM_KILLFOCUS || (msg == WM_ACTIVATEAPP && wParam == FALSE)) {
        SetRebindTarget(RebindTarget::None);
        std::memset(s_swallowedKey, 0, sizeof(s_swallowedKey));
        s_swallowedMouseBtn = 0;
    }

    const bool anyUiOpen = AnyOverlayUiOpen();
    const bool imguiReady = g_imguiReady.load(std::memory_order_acquire);
    const bool typingInTextBox = anyUiOpen && imguiReady &&
        g_imguiWantTextInput.load(std::memory_order_relaxed);

    if ((msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) && !(lParam & 0x40000000)) {
        const int target = g_rebindTarget.load(std::memory_order_relaxed);
        if (target != static_cast<int>(RebindTarget::None)) {
            if (wParam < 256) s_swallowedKey[wParam] = true;
            if (wParam == VK_ESCAPE) {
                SetRebindTarget(RebindTarget::None);
                return 0;
            }
            if (IsModifierKey(wParam)) return 0;

            const KeyBind newBind{ static_cast<int>(wParam), GetCurrentModifiers(true) };
            bool updated = false;
            bool shouldSave = false;
            {
                std::lock_guard<std::mutex> lock(g_cfgMutex);
                if (target == static_cast<int>(RebindTarget::ToggleModKey) &&
                    newBind != g_cfg.menuBind && newBind != g_cfg.cycleAudioBind) {
                    g_cfg.toggleModBind = newBind;
                    updated = true;
                }
                else if (target == static_cast<int>(RebindTarget::MenuKey) &&
                    newBind != g_cfg.toggleModBind && newBind != g_cfg.cycleAudioBind) {
                    g_cfg.menuBind = newBind;
                    updated = true;
                }
                else if (target == static_cast<int>(RebindTarget::CycleAudioKey) &&
                    newBind != g_cfg.toggleModBind && newBind != g_cfg.menuBind) {
                    g_cfg.cycleAudioBind = newBind;
                    updated = true;
                }
                if (updated) SyncFastConfigAtomicsLocked(g_cfg);
                shouldSave = updated && g_cfg.keybindsConfigured;
            }
            if (shouldSave) SaveConfig();
            SetRebindTarget(RebindTarget::None);
            return 0;
        }

        if (!g_firstTimeSetupOpen.load(std::memory_order_relaxed) &&
            !typingInTextBox &&
            !IsModifierKey(wParam)) {
            const int pressedVk = static_cast<int>(wParam);
            const uint64_t menuPacked = g_menuBindPacked.load(std::memory_order_relaxed);
            const uint64_t togglePacked = g_toggleBindPacked.load(std::memory_order_relaxed);
            const uint64_t cyclePacked = g_cycleAudioBindPacked.load(std::memory_order_relaxed);
            const bool allowToggleKey = g_enableToggleKeybindFast.load(std::memory_order_relaxed);
            const bool allowCycleKey = g_enableCycleAudioKeybindFast.load(std::memory_order_relaxed);

            const bool vkMatchesMenu = (pressedVk == UnpackKeyBindVk(menuPacked));
            const bool vkMatchesToggle = allowToggleKey && (pressedVk == UnpackKeyBindVk(togglePacked));
            const bool vkMatchesCycle = allowCycleKey && (pressedVk == UnpackKeyBindVk(cyclePacked));

            if ((vkMatchesMenu || vkMatchesToggle || vkMatchesCycle) && !IsAnotherModRebinding()) {
                const uint32_t mods = GetCurrentModifiers(true);
                if (vkMatchesMenu && mods == UnpackKeyBindMods(menuPacked)) {
                    const bool nextOpen = !g_menuOpen.load(std::memory_order_relaxed);
                    g_menuOpen.store(nextOpen, std::memory_order_relaxed);
                    if (!nextOpen) SetRebindTarget(RebindTarget::None);
                    if (wParam < 256) s_swallowedKey[wParam] = true;
                    return 0;
                }
                if (vkMatchesToggle && mods == UnpackKeyBindMods(togglePacked) &&
                    g_resolverReady.load(std::memory_order_acquire)) {
                    static ULONGLONG s_lastToggleKeyTick = 0;
                    const ULONGLONG nowTick = GetTickCount64();
                    if (nowTick - s_lastToggleKeyTick >= 250) {
                        s_lastToggleKeyTick = nowTick;
                        SetModEnabledState(!g_modEnabled.load(std::memory_order_relaxed));
                    }
                    if (wParam < 256) s_swallowedKey[wParam] = true;
                    return 0;
                }
                if (vkMatchesCycle && mods == UnpackKeyBindMods(cyclePacked)) {
                    static ULONGLONG s_lastCycleKeyTick = 0;
                    const ULONGLONG nowTick = GetTickCount64();
                    if (nowTick - s_lastCycleKeyTick >= 250) {
                        s_lastCycleKeyTick = nowTick;
                        CycleAudioChoice();
                    }
                    if (wParam < 256) s_swallowedKey[wParam] = true;
                    return 0;
                }
            }
        }
    }

    bool isMouseDown = false;
    bool isMouseUp = false;
    const uint8_t mouseBtnMask = MouseMsgButtonMask(msg, wParam, &isMouseDown, &isMouseUp);
    const bool isMouseWheel = (msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL);
    const bool matchingSwallowedUp = isMouseUp && ((s_swallowedMouseBtn & mouseBtnMask) != 0);

    bool wantCaptureMouseNow = false;
    if (imguiReady && (anyUiOpen || matchingSwallowedUp)) {
        std::lock_guard<std::recursive_mutex> lock(g_imguiMutex);
        if (g_imguiReady.load(std::memory_order_acquire)) {
            ImGui_ImplWin32_WndProcHandler(hwnd, msg, wParam, lParam);
            wantCaptureMouseNow = anyUiOpen && ImGui::GetIO().WantCaptureMouse;
        }
    }

    if (isMouseDown && wantCaptureMouseNow) {
        s_swallowedMouseBtn |= mouseBtnMask;
        return 0;
    }
    if (matchingSwallowedUp) {
        s_swallowedMouseBtn &= static_cast<uint8_t>(~mouseBtnMask);
        return 0;
    }
    if (isMouseWheel && wantCaptureMouseNow) {
        return 0;
    }

    if ((msg == WM_KEYUP || msg == WM_SYSKEYUP) && wParam < 256 && s_swallowedKey[wParam]) {
        s_swallowedKey[wParam] = false;
        return 0;
    }

    WNDPROC prev = g_origWndProc.load(std::memory_order_acquire);
    return prev ? CallWindowProcW(prev, hwnd, msg, wParam, lParam)
        : DefWindowProcW(hwnd, msg, wParam, lParam);
}

static DWORD WINAPI OpenUrlWorkerThread(LPVOID param) {
    std::string* url = static_cast<std::string*>(param);
    if (url) {
        if (IsHttpOrHttpsUrl(*url, kIsTestBuild)) {
            ShellExecuteA(nullptr, "open", url->c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
        delete url;
    }
    return 0;
}

static void OpenUrlAsync(const std::string& url) {
    if (!IsHttpOrHttpsUrl(url, kIsTestBuild)) return;
    auto* copy = new (std::nothrow) std::string(url);
    if (!copy) return;
    HANDLE t = CreateThread(nullptr, 0, OpenUrlWorkerThread, copy, 0, nullptr);
    if (t) CloseHandle(t);
    else delete copy;
}

static void HelpMarker(const char* desc) {
    ImGui::SameLine();
    ImGui::TextDisabled("(?)");
    if (ImGui::BeginItemTooltip()) {
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 35.0f);
        ImGui::TextUnformatted(desc);
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

static void TextLink(const char* label, const char* url) {
    const ImVec4 linkCol = ImVec4(0.40f, 0.72f, 1.00f, 1.00f);
    const ImVec4 hoverCol = ImVec4(0.60f, 0.85f, 1.00f, 1.00f);

    ImGui::TextColored(linkCol, "%s", label);
    if (ImGui::IsItemHovered()) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        const ImVec2 min = ImGui::GetItemRectMin();
        const ImVec2 max = ImGui::GetItemRectMax();
        ImGui::GetWindowDrawList()->AddLine(
            ImVec2(min.x, max.y),
            ImVec2(max.x, max.y),
            ImGui::GetColorU32(hoverCol)
        );
        if (ImGui::BeginItemTooltip()) {
            ImGui::TextUnformatted(url);
            ImGui::EndTooltip();
        }
        if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            g_pendingShellUrl = url;
        }
    }
}

static void DrawRebindButton(
    const char* actionName,
    RebindTarget targetKind,
    int currentTarget,
    const std::string& heldMods,
    const std::string& bindStr,
    const char* suffix
) {
    if (currentTarget == static_cast<int>(targetKind)) {
        std::string prompt = std::string(actionName) + ": " + heldMods + "Press key... (ESC to cancel)";
        ImGui::Button(prompt.c_str());
    }
    else {
        std::string label = std::string(actionName) + " Shortcut: " + bindStr + " " + suffix;
        if (ImGui::Button(label.c_str())) SetRebindTarget(targetKind);
    }
}

static void PositionBadgeWindow(
    const ImGuiIO& io,
    BadgeAnchor anchor,
    int slot,
    float slotStride,
    int& customX,
    int& customY,
    bool draggableNow,
    bool& applyCustomPosOnce
) {
    constexpr float kMargin = 12.0f;
    const float maxX = (std::max)(0.0f, io.DisplaySize.x - 40.0f);
    const float maxY = (std::max)(0.0f, io.DisplaySize.y - 20.0f);
    if (anchor == BadgeAnchor::Custom) {
        if (customX < 0 || customY < 0) {
            customX = static_cast<int>(kMargin);
            customY = static_cast<int>(std::clamp(io.DisplaySize.y - 52.0f, kMargin, (std::max)(kMargin, maxY)));
            applyCustomPosOnce = true;
        }
        if (!draggableNow || applyCustomPosOnce) {
            const float cx = std::clamp(static_cast<float>(customX), 0.0f, maxX);
            const float cy = std::clamp(static_cast<float>(customY), 0.0f, maxY);
            ImGui::SetNextWindowPos(ImVec2(cx, cy), ImGuiCond_Always, ImVec2(0.0f, 0.0f));
            applyCustomPosOnce = false;
        }
        return;
    }

    const float stackOffset = static_cast<float>(slot) * slotStride;
    ImVec2 pos{};
    ImVec2 pivot{};
    switch (anchor) {
    case BadgeAnchor::BottomLeft:
        pos = ImVec2(kMargin, io.DisplaySize.y - kMargin - stackOffset);
        pivot = ImVec2(0.0f, 1.0f);
        break;
    case BadgeAnchor::BottomRight:
        pos = ImVec2(io.DisplaySize.x - kMargin, io.DisplaySize.y - kMargin - stackOffset);
        pivot = ImVec2(1.0f, 1.0f);
        break;
    case BadgeAnchor::TopLeft:
        pos = ImVec2(kMargin, kMargin + stackOffset);
        pivot = ImVec2(0.0f, 0.0f);
        break;
    case BadgeAnchor::TopRight:
        pos = ImVec2(io.DisplaySize.x - kMargin, kMargin + stackOffset);
        pivot = ImVec2(1.0f, 0.0f);
        break;
    default:
        break;
    }
    ImGui::SetNextWindowPos(pos, ImGuiCond_Always, pivot);
}

struct ChangelogSegment {
    bool isLink = false;
    std::string text;
    std::string url;
};

static std::vector<ChangelogSegment> ParseChangelogSegments(const std::string& raw) {
    std::vector<ChangelogSegment> out;
    size_t pos = 0;

    while (pos < raw.size()) {
        const size_t openBracket = raw.find('[', pos);
        if (openBracket == std::string::npos) {
            out.push_back({ false, raw.substr(pos), {} });
            break;
        }

        const size_t closeBracket = raw.find(']', openBracket + 1);
        if (closeBracket == std::string::npos) {
            out.push_back({ false, raw.substr(pos), {} });
            break;
        }

        const bool hasParen = (closeBracket + 1 < raw.size() && raw[closeBracket + 1] == '(');
        const size_t closeParen = hasParen ? raw.find(')', closeBracket + 2) : std::string::npos;

        if (!hasParen || closeParen == std::string::npos) {
            out.push_back({ false, raw.substr(pos, closeBracket - pos + 1), {} });
            pos = closeBracket + 1;
            continue;
        }

        if (openBracket > pos) {
            out.push_back({ false, raw.substr(pos, openBracket - pos), {} });
        }

        const std::string label = raw.substr(openBracket + 1, closeBracket - (openBracket + 1));
        const std::string url = raw.substr(closeBracket + 2, closeParen - (closeBracket + 2));
        if (!label.empty() && IsHttpOrHttpsUrl(url, kIsTestBuild)) {
            out.push_back({ true, label, url });
        }
        else {
            out.push_back({ false, raw.substr(openBracket, closeParen - openBracket + 1), {} });
        }

        pos = closeParen + 1;
    }

    return out;
}

static void DrawChangelogWithLinks(const std::string& rawChangelog, float wrapWidth) {
    static std::string s_cachedRawChangelog;
    static std::vector<ChangelogSegment> s_cachedSegments;
    if (rawChangelog != s_cachedRawChangelog) {
        s_cachedSegments = ParseChangelogSegments(rawChangelog);
        s_cachedRawChangelog = rawChangelog;
    }

    const float maxRight = ImGui::GetCursorPosX() + wrapWidth;
    const float leftPad = ImGui::GetStyle().WindowPadding.x;
    int idCounter = 0;

    for (const auto& seg : s_cachedSegments) {
        if (!seg.isLink) {
            const char* base = seg.text.data();
            const size_t textLen = seg.text.size();
            size_t lineStart = 0;
            while (lineStart <= textLen) {
                const size_t nl = seg.text.find('\n', lineStart);
                const bool hasNewline = (nl != std::string::npos);
                const size_t lineEnd = hasNewline ? nl : textLen;

                size_t wordStart = lineStart;
                while (wordStart < lineEnd) {
                    size_t spacePos = seg.text.find(' ', wordStart);
                    if (spacePos == std::string::npos || spacePos >= lineEnd) {
                        spacePos = lineEnd;
                    }
                    else {
                        ++spacePos; // Include trailing space
                    }

                    const char* tokBegin = base + wordStart;
                    const char* tokEnd = base + spacePos;
                    const float tokenW = ImGui::CalcTextSize(tokBegin, tokEnd).x;
                    if (ImGui::GetCursorPosX() > leftPad &&
                        ImGui::GetCursorPosX() + tokenW > maxRight) {
                        ImGui::NewLine();
                    }

                    ImGui::PushID(idCounter++);
                    ImGui::TextUnformatted(tokBegin, tokEnd);
                    ImGui::PopID();
                    ImGui::SameLine(0.0f, 0.0f);

                    wordStart = spacePos;
                }

                if (hasNewline) {
                    ImGui::NewLine();
                    lineStart = nl + 1;
                }
                else {
                    break;
                }
            }
        }
        else {
            const float linkW = ImGui::CalcTextSize(seg.text.c_str()).x;
            if (ImGui::GetCursorPosX() > leftPad &&
                ImGui::GetCursorPosX() + linkW > maxRight) {
                ImGui::NewLine();
            }

            ImGui::PushID(idCounter++);
            TextLink(seg.text.c_str(), seg.url.c_str());
            ImGui::PopID();
            ImGui::SameLine(0.0f, 0.0f);
        }
    }

    ImGui::NewLine();
}

static const UpdateInfo& GetCachedUpdateInfo() {
    static UpdateInfo s_cached{};
    static uint64_t s_cachedVer = 0;
    const uint64_t curVer = g_updateInfoVersion.load(std::memory_order_acquire);
    if (curVer != s_cachedVer) {
        std::lock_guard<std::mutex> lock(g_updateMutex);
        s_cached = g_updateInfo;
        s_cachedVer = curVer;
    }
    return s_cached;
}

static void DrawOverlays() {
    ImGuiIO& io = ImGui::GetIO();
    const bool menuOpen = g_menuOpen.load(std::memory_order_relaxed);
    const bool setupOpen = g_firstTimeSetupOpen.load(std::memory_order_relaxed);
    const bool updatePopupOpen = g_updatePopupOpen.load(std::memory_order_relaxed);
    const bool modEnabled = g_modEnabled.load(std::memory_order_relaxed);
    const bool resolverReady = g_resolverReady.load(std::memory_order_acquire);
    const bool resolverDone = g_resolverDone.load(std::memory_order_acquire);
    const bool validDisplaySize = (io.DisplaySize.x >= 100.0f && io.DisplaySize.y >= 100.0f);
    io.MouseDrawCursor = (menuOpen || setupOpen || updatePopupOpen);
    const char* displayModTitle = kIsTestBuild ? "Tekken 8 Welcome Announcer [TEST]" : kModName;

    if (menuOpen != g_wasMenuOpen) {
        g_applyBadgeCustomPosOnce = true;
        g_applyToastCustomPosOnce = true;
        if (!menuOpen && (g_badgePosDirty || g_toastPosDirty)) {
            SaveConfig();
            g_badgePosDirty = false;
            g_toastPosDirty = false;
        }
        g_wasMenuOpen = menuOpen;
    }
    g_wasSetupOpen = setupOpen;
    g_wasUpdatePopupOpen = updatePopupOpen;

    static AnnouncerConfig s_uiSnap{};
    static uint64_t s_uiSnapVersion = 0;
    static std::string s_cachedToggleBindStr;
    static std::string s_cachedMenuBindStr;
    static std::string s_cachedCycleBindStr;
    static std::string s_cachedStatusText;
    static bool s_cachedStatusModEnabled = false;
    static char s_label1Buf[kLabelBufSize]{};
    static char s_label2Buf[kLabelBufSize]{};
    static bool s_labelBufsInit = false;

    const uint64_t curCfgVer = g_cfgVersion.load(std::memory_order_acquire);
    if (s_uiSnapVersion != curCfgVer) {
        {
            std::lock_guard<std::mutex> lock(g_cfgMutex);
            s_uiSnap = g_cfg;
        }
        s_cachedToggleBindStr = FormatKeyBind(s_uiSnap.toggleModBind);
        s_cachedMenuBindStr = FormatKeyBind(s_uiSnap.menuBind);
        s_cachedCycleBindStr = FormatKeyBind(s_uiSnap.cycleAudioBind);
        s_cachedStatusText = BuildAnnouncerStatusText(s_uiSnap, modEnabled);
        s_cachedStatusModEnabled = modEnabled;
        if (!s_labelBufsInit) {
            std::snprintf(s_label1Buf, sizeof(s_label1Buf), "%s", s_uiSnap.labelAudio1.c_str());
            std::snprintf(s_label2Buf, sizeof(s_label2Buf), "%s", s_uiSnap.labelAudio2.c_str());
            s_labelBufsInit = true;
        }
        s_uiSnapVersion = curCfgVer;
    }
    else if (s_cachedStatusModEnabled != modEnabled) {
        s_cachedStatusText = BuildAnnouncerStatusText(s_uiSnap, modEnabled);
        s_cachedStatusModEnabled = modEnabled;
    }
    AnnouncerConfig& snap = s_uiSnap;

    const std::string& statusText = s_cachedStatusText;
    const float slotStride = ImGui::GetTextLineHeight() + ImGui::GetStyle().WindowPadding.y * 2.0f + 8.0f;

    // Detect enable/disable toggle event for status notification overlay
    const uint64_t currentToastSeq = g_statusToastSeq.load(std::memory_order_acquire);
    if (currentToastSeq != g_lastHandledToastSeq) {
        g_lastHandledToastSeq = currentToastSeq;
        if (snap.showStatusToast) {
            g_toastStartTick = GetTickCount64();
            g_toastActive = true;
            if (snap.statusToastAnchor == static_cast<int>(StatusToastAnchor::SameAsStartupBadge)) {
                g_badgeExpired = true;
            }
        }
    }

    // 1. Startup confirmation badge
    float badgeAlpha = 1.0f;
    if (snap.showStartupBadge && !g_badgeExpired && resolverDone) {
        const ULONGLONG now = GetTickCount64();
        if (g_badgeStartTick == 0) g_badgeStartTick = now;
        const ULONGLONG totalMs = static_cast<ULONGLONG>(snap.startupBadgeSeconds) * 1000ULL;
        const ULONGLONG elapsed = now - g_badgeStartTick;
        if (elapsed >= totalMs) {
            g_badgeExpired = true;
        }
        else if (totalMs - elapsed < 1000ULL) {
            badgeAlpha = static_cast<float>(totalMs - elapsed) / 1000.0f;
        }
    }

    const bool toastSharesBadgePos = (snap.statusToastAnchor == static_cast<int>(StatusToastAnchor::SameAsStartupBadge));
    const bool showBadgePreview = menuOpen && snap.showStartupBadge && !(g_toastActive && toastSharesBadgePos);
    const bool showBadge = snap.showStartupBadge && (!g_badgeExpired || showBadgePreview);
    if (showBadgePreview) badgeAlpha = 1.0f;

    if (showBadge) {
        const auto anchor = static_cast<BadgeAnchor>(snap.badgeAnchor);
        const bool isCustom = (anchor == BadgeAnchor::Custom);
        const bool draggableNow = isCustom && menuOpen;

        int slot = 0;
        if (isCustom) ReleaseBadgeSlot();
        else slot = AcquireBadgeSlot(snap.badgeAnchor);

        int badgeX = snap.badgeCustomX;
        int badgeY = snap.badgeCustomY;
        if (validDisplaySize) {
            PositionBadgeWindow(io, anchor, slot, slotStride,
                badgeX, badgeY, draggableNow, g_applyBadgeCustomPosOnce);
            if (badgeX != snap.badgeCustomX || badgeY != snap.badgeCustomY) {
                {
                    std::lock_guard<std::mutex> lock(g_cfgMutex);
                    g_cfg.badgeCustomX = badgeX;
                    g_cfg.badgeCustomY = badgeY;
                }
                snap.badgeCustomX = badgeX;
                snap.badgeCustomY = badgeY;
            }
        }

        ImGuiWindowFlags badgeFlags =
            ImGuiWindowFlags_NoDecoration |
            ImGuiWindowFlags_AlwaysAutoResize |
            ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoFocusOnAppearing |
            ImGuiWindowFlags_NoNav;
        if (!draggableNow) badgeFlags |= ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoMove;

        ImGui::SetNextWindowBgAlpha(0.72f * badgeAlpha);
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, badgeAlpha);
        if (ImGui::Begin("##WelcomeAnnouncerStartupBadge", nullptr, badgeFlags)) {
            if (!resolverDone) {
                ImGui::Text("%s: Initializing...", displayModTitle);
            }
            else if (resolverReady) {
                if (draggableNow) {
                    ImGui::Text("%s: %s | [%s] Toggle | [%s] Menu | [%s] Cycle  (Drag to move)",
                        displayModTitle,
                        statusText.c_str(),
                        s_cachedToggleBindStr.c_str(),
                        s_cachedMenuBindStr.c_str(),
                        s_cachedCycleBindStr.c_str());
                }
                else {
                    ImGui::Text("%s: %s | [%s] Toggle | [%s] Menu | [%s] Cycle",
                        displayModTitle,
                        statusText.c_str(),
                        s_cachedToggleBindStr.c_str(),
                        s_cachedMenuBindStr.c_str(),
                        s_cachedCycleBindStr.c_str());
                }
            }
            else {
                const std::string statusCopy = GetResolverStatusCopy();
                ImGui::Text("%s Error: %s", displayModTitle, statusCopy.c_str());
            }

            if (draggableNow && validDisplaySize) {
                const ImVec2 curPos = ImGui::GetWindowPos();
                const float maxX = (std::max)(0.0f, io.DisplaySize.x - 40.0f);
                const float maxY = (std::max)(0.0f, io.DisplaySize.y - 20.0f);
                const int nx = static_cast<int>(std::clamp(curPos.x, 0.0f, maxX));
                const int ny = static_cast<int>(std::clamp(curPos.y, 0.0f, maxY));
                if (nx != snap.badgeCustomX || ny != snap.badgeCustomY) {
                    {
                        std::lock_guard<std::mutex> lock(g_cfgMutex);
                        g_cfg.badgeCustomX = nx;
                        g_cfg.badgeCustomY = ny;
                    }
                    snap.badgeCustomX = nx;
                    snap.badgeCustomY = ny;
                    g_badgePosDirty = true;
                }
                if (g_badgePosDirty && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                    SaveConfig();
                    g_badgePosDirty = false;
                }
            }
        }
        ImGui::End();
        ImGui::PopStyleVar();
    }
    else {
        ReleaseBadgeSlot();
    }

    // 2. Enable/Disable status notification overlay
    float toastAlpha = 1.0f;
    if (g_toastActive) {
        const ULONGLONG now = GetTickCount64();
        const ULONGLONG totalMs = static_cast<ULONGLONG>(snap.statusToastSeconds) * 1000ULL;
        const ULONGLONG elapsed = now - g_toastStartTick;
        if (elapsed >= totalMs) {
            g_toastActive = false;
        }
        else if (totalMs - elapsed < 750ULL) {
            toastAlpha = static_cast<float>(totalMs - elapsed) / 750.0f;
        }
    }

    const bool showSeparateToastPreview = menuOpen && snap.showStatusToast && !toastSharesBadgePos;
    const bool showToast = snap.showStatusToast && (g_toastActive || showSeparateToastPreview);
    if (showSeparateToastPreview && !g_toastActive) toastAlpha = 1.0f;

    if (showToast) {
        BadgeAnchor effectiveAnchor = BadgeAnchor::BottomLeft;
        int curX = -1;
        int curY = -1;
        bool* applyOncePtr = nullptr;
        bool draggableNow = false;
        int slot = 0;

        if (toastSharesBadgePos) {
            effectiveAnchor = static_cast<BadgeAnchor>(snap.badgeAnchor);
            curX = snap.badgeCustomX;
            curY = snap.badgeCustomY;
            applyOncePtr = &g_applyBadgeCustomPosOnce;
            draggableNow = (effectiveAnchor == BadgeAnchor::Custom) && menuOpen;
            if (effectiveAnchor == BadgeAnchor::Custom) ReleaseToastSlot();
            else slot = AcquireToastSlot(static_cast<int>(effectiveAnchor));
        }
        else {
            effectiveAnchor = static_cast<BadgeAnchor>(snap.statusToastAnchor - 1);
            curX = snap.statusToastCustomX;
            curY = snap.statusToastCustomY;
            applyOncePtr = &g_applyToastCustomPosOnce;
            draggableNow = (effectiveAnchor == BadgeAnchor::Custom) && menuOpen;
            if (effectiveAnchor == BadgeAnchor::Custom) ReleaseToastSlot();
            else slot = AcquireToastSlot(static_cast<int>(effectiveAnchor));
        }

        const int origX = curX;
        const int origY = curY;
        if (validDisplaySize) {
            PositionBadgeWindow(io, effectiveAnchor, slot, slotStride,
                curX, curY, draggableNow, *applyOncePtr);
            if (curX != origX || curY != origY) {
                {
                    std::lock_guard<std::mutex> lock(g_cfgMutex);
                    if (toastSharesBadgePos) {
                        g_cfg.badgeCustomX = curX;
                        g_cfg.badgeCustomY = curY;
                    }
                    else {
                        g_cfg.statusToastCustomX = curX;
                        g_cfg.statusToastCustomY = curY;
                    }
                }
                if (toastSharesBadgePos) {
                    snap.badgeCustomX = curX;
                    snap.badgeCustomY = curY;
                }
                else {
                    snap.statusToastCustomX = curX;
                    snap.statusToastCustomY = curY;
                }
            }
        }

        ImGuiWindowFlags toastFlags =
            ImGuiWindowFlags_NoDecoration |
            ImGuiWindowFlags_AlwaysAutoResize |
            ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoFocusOnAppearing |
            ImGuiWindowFlags_NoNav;
        if (!draggableNow) toastFlags |= ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoMove;

        ImGui::SetNextWindowBgAlpha(0.76f * toastAlpha);
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, toastAlpha);
        if (ImGui::Begin("##WelcomeAnnouncerStatusToast", nullptr, toastFlags)) {
            if (draggableNow) {
                ImGui::Text("%s: %s  (Drag to move)",
                    displayModTitle,
                    statusText.c_str());
            }
            else {
                ImGui::Text("%s: %s",
                    displayModTitle,
                    statusText.c_str());
            }

            if (draggableNow && validDisplaySize) {
                const ImVec2 winPos = ImGui::GetWindowPos();
                const float maxX = (std::max)(0.0f, io.DisplaySize.x - 40.0f);
                const float maxY = (std::max)(0.0f, io.DisplaySize.y - 20.0f);
                const int nx = static_cast<int>(std::clamp(winPos.x, 0.0f, maxX));
                const int ny = static_cast<int>(std::clamp(winPos.y, 0.0f, maxY));
                bool& dirtyRef = toastSharesBadgePos ? g_badgePosDirty : g_toastPosDirty;
                if (nx != curX || ny != curY) {
                    {
                        std::lock_guard<std::mutex> lock(g_cfgMutex);
                        if (toastSharesBadgePos) {
                            g_cfg.badgeCustomX = nx;
                            g_cfg.badgeCustomY = ny;
                        }
                        else {
                            g_cfg.statusToastCustomX = nx;
                            g_cfg.statusToastCustomY = ny;
                        }
                    }
                    if (toastSharesBadgePos) {
                        snap.badgeCustomX = nx;
                        snap.badgeCustomY = ny;
                    }
                    else {
                        snap.statusToastCustomX = nx;
                        snap.statusToastCustomY = ny;
                    }
                    dirtyRef = true;
                }
                if (dirtyRef && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                    SaveConfig();
                    dirtyRef = false;
                }
            }
        }
        ImGui::End();
        ImGui::PopStyleVar();
    }
    else {
        ReleaseToastSlot();
    }

    // 3. First-Time Keybind Setup popup
    if (setupOpen) {
        const int slot = AcquireSetupSlot();
        const float offset = static_cast<float>(slot) * 40.0f;
        ImGui::SetNextWindowPos(
            ImVec2(io.DisplaySize.x * 0.5f + offset, io.DisplaySize.y * 0.5f + offset),
            ImGuiCond_FirstUseEver,
            ImVec2(0.5f, 0.5f)
        );
        ImGui::SetNextWindowSize(ImVec2(460.0f, 0.0f), ImGuiCond_FirstUseEver);

        if (ImGui::Begin("Tekken 8 Welcome Announcer - First-Time Setup", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse)) {
            ImGui::TextWrapped("Set your shortcuts for Tekken 8 Welcome Announcer. Supports single keys or modifier + key combinations (e.g. L-Ctrl + F1).");
            ImGui::TextDisabled("Use distinct shortcuts if multiple ASI mods are installed.");
            ImGui::Separator();

            const int target = g_rebindTarget.load(std::memory_order_relaxed);
            const std::string heldMods = (target != static_cast<int>(RebindTarget::None))
                ? FormatModifiers(GetCurrentModifiers(false)) : "";

            DrawRebindButton("Enable/Disable Mod", RebindTarget::ToggleModKey, target, heldMods, s_cachedToggleBindStr, "(Click to Rebind)");
            DrawRebindButton("Overlay Menu", RebindTarget::MenuKey, target, heldMods, s_cachedMenuBindStr, "(Click to Rebind)");
            DrawRebindButton("Cycle Audio", RebindTarget::CycleAudioKey, target, heldMods, s_cachedCycleBindStr, "(Click to Rebind)");

            ImGui::Separator();

            if (ImGui::Button("Save & Continue")) {
                SetRebindTarget(RebindTarget::None);
                {
                    std::lock_guard<std::mutex> lock(g_cfgMutex);
                    g_cfg.keybindsConfigured = true;
                    SyncFastConfigAtomicsLocked(g_cfg);
                }
                snap.keybindsConfigured = true;
                SaveConfig();
                g_firstTimeSetupOpen.store(false, std::memory_order_relaxed);
                ReleaseSetupSlot();
            }
            ImGui::SameLine();
            if (ImGui::Button("Reset Defaults (F1 / L-Ctrl + F1 / L-Shift + F1)")) {
                std::lock_guard<std::mutex> lock(g_cfgMutex);
                g_cfg.toggleModBind = { VK_F1, MOD_NONE };
                g_cfg.menuBind = { VK_F1, MOD_LCTRL };
                g_cfg.cycleAudioBind = { VK_F1, MOD_LSHIFT };
                SyncFastConfigAtomicsLocked(g_cfg);
            }
        }
        ImGui::End();
    }
    else {
        ReleaseSetupSlot();
    }

    // 3b. New Update Available popup (non-forced, with changelog & restart reminder)
    if (updatePopupOpen) {
        const UpdateInfo& updSnap = GetCachedUpdateInfo();

        const int slot = AcquireUpdateSlot();
        const float offset = static_cast<float>(slot) * 40.0f;
        ImGui::SetNextWindowPos(
            ImVec2(io.DisplaySize.x * 0.5f + offset, io.DisplaySize.y * 0.5f + offset),
            ImGuiCond_FirstUseEver,
            ImVec2(0.5f, 0.5f)
        );
        ImGui::SetNextWindowSize(ImVec2(480.0f, 0.0f), ImGuiCond_FirstUseEver);

        bool popupKeepOpen = true;
        const char* popupTitle = kIsTestBuild
            ? "Tekken 8 Welcome Announcer [TEST] - New Update Available"
            : "Tekken 8 Welcome Announcer - New Update Available";
        if (ImGui::Begin(popupTitle, &popupKeepOpen, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse)) {
            if (kIsTestBuild) {
                ImGui::TextColored(ImVec4(1.0f, 0.78f, 0.25f, 1.0f), "[TEST BUILD]");
                ImGui::SameLine();
            }
            ImGui::Text("Current: v%s  ->  Latest: v%s", kModVersion, updSnap.latestVersion.c_str());
            ImGui::Separator();

            ImGui::TextDisabled("Changelog:");
            ImGui::BeginChild("##WelcomeAnnouncerChangelogScroll", ImVec2(455.0f, 150.0f), ImGuiChildFlags_Borders);
            const float wrapWidth = ImGui::GetContentRegionAvail().x;
            DrawChangelogWithLinks(updSnap.changelog, wrapWidth);
            ImGui::EndChild();

            ImGui::Separator();

            const bool workerBusy = g_updateWorkerRunning.load(std::memory_order_relaxed);
            const bool installedThisSession = g_updateInstalledInSession.load(std::memory_order_relaxed);
            if (updSnap.state == UpdateState::Checking) {
                ImGui::TextDisabled("%s", updSnap.statusMessage.empty() ? "Checking for updates..." : updSnap.statusMessage.c_str());
                if (ImGui::Button("Close")) {
                    popupKeepOpen = false;
                }
            }
            else if (updSnap.state == UpdateState::Downloading) {
                float frac = 0.0f;
                if (updSnap.totalBytes > 0) {
                    frac = std::clamp(static_cast<float>(updSnap.bytesDownloaded) / static_cast<float>(updSnap.totalBytes), 0.0f, 1.0f);
                }
                ImGui::ProgressBar(frac, ImVec2(-1.0f, 0.0f));
                ImGui::TextDisabled("%s", updSnap.statusMessage.c_str());
            }
            else if (updSnap.state == UpdateState::Installed) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.45f, 0.95f, 0.45f, 1.0f));
                ImGui::TextWrapped("Update installed (v%s). Restart Tekken 8 to apply the new version.", updSnap.latestVersion.c_str());
                ImGui::PopStyleColor();

                if (!updSnap.backupAsiName.empty()) {
                    ImGui::TextDisabled("Backup saved: %s%s%s",
                        updSnap.backupAsiName.c_str(),
                        updSnap.backupIniName.empty() ? "" : " & ",
                        updSnap.backupIniName.c_str());
                }
                ImGui::TextDisabled("You can keep using the mod normally during this session.");

                if (ImGui::Button("Close")) {
                    popupKeepOpen = false;
                }
            }
            else if (updSnap.state == UpdateState::UpToDate) {
                ImGui::TextDisabled("%s", updSnap.statusMessage.empty() ? "Up to date." : updSnap.statusMessage.c_str());
                if (ImGui::Button("Close")) {
                    popupKeepOpen = false;
                }
            }
            else if (updSnap.state == UpdateState::Error) {
                ImGui::TextColored(ImVec4(1.0f, 0.38f, 0.38f, 1.0f), "Update failed: %s", updSnap.statusMessage.c_str());
                ImGui::BeginDisabled(workerBusy || installedThisSession);
                if (ImGui::Button("Retry")) {
                    if (updSnap.downloadUrl.empty()) {
                        StartUpdateCheckAsync(true);
                    }
                    else {
                        StartUpdateDownloadAsync();
                    }
                }
                ImGui::EndDisabled();
                ImGui::SameLine();
                if (ImGui::Button("Open Release Page") && IsHttpOrHttpsUrl(updSnap.releasePageUrl, kIsTestBuild)) {
                    g_pendingShellUrl = updSnap.releasePageUrl;
                }
                ImGui::SameLine();
                if (ImGui::Button("Close")) {
                    popupKeepOpen = false;
                }
            }
            else {
                ImGui::TextDisabled("Your settings will be preserved. The new version applies on next launch.");
                ImGui::BeginDisabled(workerBusy || updSnap.downloadUrl.empty() || installedThisSession);
                if (ImGui::Button("Update Now")) {
                    StartUpdateDownloadAsync();
                }
                ImGui::EndDisabled();
                ImGui::SameLine();
                if (ImGui::Button("Later")) {
                    popupKeepOpen = false;
                }
                ImGui::SameLine();
                if (ImGui::Button("Don't Show Again")) {
                    {
                        std::lock_guard<std::mutex> lock(g_cfgMutex);
                        g_cfg.checkForUpdatesOnLaunch = false;
                        SyncFastConfigAtomicsLocked(g_cfg);
                    }
                    snap.checkForUpdatesOnLaunch = false;
                    SaveConfig();
                    popupKeepOpen = false;
                }
            }
        }
        ImGui::End();

        if (!popupKeepOpen) {
            g_updatePopupOpen.store(false, std::memory_order_relaxed);
            ReleaseUpdateSlot();
        }
    }
    else {
        ReleaseUpdateSlot();
    }

    // 4. Settings GUI window (with progressive disclosure)
    if (menuOpen) {
        bool open = true;
        ImGui::SetNextWindowSizeConstraints(
            ImVec2(430.0f, 0.0f),
            ImVec2(620.0f, (std::max)(300.0f, io.DisplaySize.y - 40.0f))
        );
        ImGui::SetNextWindowSize(ImVec2(450.0f, 0.0f), ImGuiCond_FirstUseEver);
        if (ImGui::Begin(displayModTitle, &open, ImGuiWindowFlags_AlwaysAutoResize)) {
            bool configChanged = false;
            bool resetShortcutsClicked = false;

            // --- Primary Section (Always Visible) ---
            bool enabledBox = modEnabled;
            ImGui::BeginDisabled(!resolverReady);
            if (ImGui::Checkbox("Enable Mod", &enabledBox)) {
                SetModEnabledState(enabledBox);
            }
            ImGui::EndDisabled();
            HelpMarker("Enables or disables automatic Character Select welcome announcer playback.");

            if (ImGui::Checkbox("Enable Mod on Launch", &snap.enableOnLaunch)) configChanged = true;
            HelpMarker("Automatically enables Tekken 8 Welcome Announcer when Tekken 8 starts.");

            ImGui::Separator();

            // --- Collapsible Section 1: Audio Selection (Open by Default) ---
            int choiceInt = static_cast<int>(snap.audioChoice);
            if (ImGui::CollapsingHeader("Audio Selection", ImGuiTreeNodeFlags_DefaultOpen)) {
                ImGui::TextDisabled("Active Voice Line");
                HelpMarker(
                    "Select which unused SystemNarration audio file plays when the Character Select screen loads:\n"
                    "- 1034863535.wem: \"Welcome to the King of Iron Fist Tournament\" (default)\n"
                    "- 877882997.wem: \"Welcome to the King of Iron Fist Tournament 8\" (default)\n\n"
                    "If you use a .pak audio replacement mod, you can rename these labels under Advanced & Customization or in TekkenWelcomeAnnouncer.ini."
                );

                bool choiceChanged = false;
                const std::string radio1 = (snap.labelAudio1.empty() ? std::string(kDefaultLabel1) : snap.labelAudio1) + "###AudioChoice0";
                const std::string radio2 = (snap.labelAudio2.empty() ? std::string(kDefaultLabel2) : snap.labelAudio2) + "###AudioChoice1";

                choiceChanged |= ImGui::RadioButton(radio1.c_str(), &choiceInt, 0);
                choiceChanged |= ImGui::RadioButton(radio2.c_str(), &choiceInt, 1);
                choiceChanged |= ImGui::RadioButton("Random (50/50)###AudioChoice2", &choiceInt, 2);

                if (choiceChanged) {
                    snap.audioChoice = static_cast<AudioChoice>(choiceInt);
                    configChanged = true;
                }

                ImGui::Spacing();
                ImGui::BeginDisabled(!resolverReady);
                if (ImGui::Button("Preview Selected Audio")) {
                    RequestPreviewPlay(static_cast<AudioChoice>(choiceInt));
                }
                ImGui::SameLine();
                if (ImGui::Button("Stop")) {
                    RequestStopAudio();
                }
                ImGui::EndDisabled();
                HelpMarker("Plays or stops the currently selected audio option immediately for quick testing.");
            }

            // --- Collapsible Section 2: Advanced & Customization ---
            if (ImGui::CollapsingHeader("Advanced & Customization")) {
                if (ImGui::Checkbox("Replay on Stage Select Back-Out", &snap.replayOnStageSelectBackout)) configChanged = true;
                HelpMarker("When enabled, backing out from Stage Select to Character Select replays the announcer audio every time. Disabled by default.");

                if (ImGui::Checkbox("Replay on Side Select Back-Out", &snap.replayOnSideSelectBackout)) configChanged = true;
                HelpMarker("When enabled, backing out from Character Select to Side Select and confirming a side again replays the announcer audio. Enabled by default.");

                if (ImGui::Checkbox("Replay on Pause / Post-Match Return", &snap.replayOnReturnFromMatch)) configChanged = true;
                HelpMarker("When enabled, returning to Character Select from a match (via the pause menu or post-match menu) replays the announcer audio. Enabled by default.");

                if (ImGui::Checkbox("Stop Previous Line on Retrigger", &snap.stopPreviousOnRetrigger)) configChanged = true;
                HelpMarker("Fades out and stops any currently playing clip before starting a new one, preventing overlapping audio when backing out and re-selecting quickly.");

                ImGui::Separator();
                ImGui::TextDisabled("Custom Audio Labels");
                HelpMarker("Customize the display names shown above (useful when replacing 1034863535.wem or 877882997.wem with a .pak mod). Saved to TekkenWelcomeAnnouncer.ini.");

                ImGui::SetNextItemWidth(270.0f);
                if (ImGui::InputText("Audio 1##Label1", s_label1Buf, sizeof(s_label1Buf))) {
                    snap.labelAudio1 = (s_label1Buf[0] != '\0') ? std::string(s_label1Buf) : std::string(kDefaultLabel1);
                    configChanged = true;
                }

                ImGui::SetNextItemWidth(270.0f);
                if (ImGui::InputText("Audio 2##Label2", s_label2Buf, sizeof(s_label2Buf))) {
                    snap.labelAudio2 = (s_label2Buf[0] != '\0') ? std::string(s_label2Buf) : std::string(kDefaultLabel2);
                    configChanged = true;
                }

                if (ImGui::Button("Reset Default Labels")) {
                    std::snprintf(s_label1Buf, sizeof(s_label1Buf), "%s", kDefaultLabel1);
                    std::snprintf(s_label2Buf, sizeof(s_label2Buf), "%s", kDefaultLabel2);
                    snap.labelAudio1 = kDefaultLabel1;
                    snap.labelAudio2 = kDefaultLabel2;
                    configChanged = true;
                }
            }

            // --- Collapsible Section 3: Notifications ---
            if (ImGui::CollapsingHeader("Notifications")) {
                ImGui::TextDisabled("Startup Confirmation Badge");

                if (ImGui::Checkbox("Show Startup Badge", &snap.showStartupBadge)) configChanged = true;
                if (ImGui::SliderInt("Badge Duration (sec)", &snap.startupBadgeSeconds, 1, 15)) configChanged = true;

                static constexpr const char* kAnchorLabels[] = {
                    "Bottom-Left (Auto-Stack)",
                    "Bottom-Right (Auto-Stack)",
                    "Top-Left (Auto-Stack)",
                    "Top-Right (Auto-Stack)",
                    "Custom (Draggable)"
                };
                if (ImGui::Combo("Badge Position", &snap.badgeAnchor, kAnchorLabels, 5)) {
                    ReleaseBadgeSlot();
                    if (snap.badgeAnchor == static_cast<int>(BadgeAnchor::Custom)) {
                        g_applyBadgeCustomPosOnce = true;
                    }
                    configChanged = true;
                }

                if (snap.badgeAnchor == static_cast<int>(BadgeAnchor::Custom)) {
                    if (ImGui::Button("Reset Custom Badge Position")) {
                        const float maxY = (std::max)(12.0f, io.DisplaySize.y - 20.0f);
                        snap.badgeCustomX = 12;
                        snap.badgeCustomY = static_cast<int>(std::clamp(io.DisplaySize.y - 52.0f, 12.0f, maxY));
                        g_applyBadgeCustomPosOnce = true;
                        configChanged = true;
                    }
                }

                ImGui::Separator();
                ImGui::TextDisabled("Enable/Disable Status Overlay");

                if (ImGui::Checkbox("Show Status on Enable/Disable", &snap.showStatusToast)) configChanged = true;
                if (ImGui::SliderInt("Status Duration (sec)", &snap.statusToastSeconds, 1, 15)) configChanged = true;

                static constexpr const char* kToastAnchorLabels[] = {
                    "Same as Startup Badge",
                    "Bottom-Left (Auto-Stack)",
                    "Bottom-Right (Auto-Stack)",
                    "Top-Left (Auto-Stack)",
                    "Top-Right (Auto-Stack)",
                    "Custom (Draggable)"
                };
                if (ImGui::Combo("Status Position", &snap.statusToastAnchor, kToastAnchorLabels, 6)) {
                    ReleaseToastSlot();
                    if (snap.statusToastAnchor == static_cast<int>(StatusToastAnchor::Custom)) {
                        g_applyToastCustomPosOnce = true;
                    }
                    configChanged = true;
                }
                HelpMarker("Follows the Startup Badge position by default, or select an independent corner/custom draggable position.");

                if (snap.statusToastAnchor == static_cast<int>(StatusToastAnchor::Custom)) {
                    if (ImGui::Button("Reset Custom Status Position")) {
                        const float maxY = (std::max)(12.0f, io.DisplaySize.y - 20.0f);
                        snap.statusToastCustomX = 12;
                        snap.statusToastCustomY = static_cast<int>(std::clamp(io.DisplaySize.y - 92.0f, 12.0f, maxY));
                        g_applyToastCustomPosOnce = true;
                        configChanged = true;
                    }
                }
            }

            // --- Collapsible Section 4: Shortcuts ---
            if (ImGui::CollapsingHeader("Shortcuts")) {
                if (ImGui::Checkbox("Enable Mod Toggle Keybind", &snap.enableToggleKeybind)) configChanged = true;
                if (ImGui::Checkbox("Enable Cycle Audio Keybind", &snap.enableCycleAudioKeybind)) configChanged = true;
                HelpMarker("When enabled, pressing the Cycle Audio shortcut switches between Audio 1, Audio 2, and Random (50/50).");

                const int target = g_rebindTarget.load(std::memory_order_relaxed);
                const std::string heldMods = (target != static_cast<int>(RebindTarget::None))
                    ? FormatModifiers(GetCurrentModifiers(false)) : "";

                DrawRebindButton("Enable/Disable Mod", RebindTarget::ToggleModKey, target, heldMods, s_cachedToggleBindStr, "(Rebind)");
                DrawRebindButton("Overlay Menu", RebindTarget::MenuKey, target, heldMods, s_cachedMenuBindStr, "(Rebind)");
                DrawRebindButton("Cycle Audio", RebindTarget::CycleAudioKey, target, heldMods, s_cachedCycleBindStr, "(Rebind)");

                if (ImGui::Button("Reset Shortcuts (F1 / L-Ctrl + F1 / L-Shift + F1)")) {
                    snap.toggleModBind = { VK_F1, MOD_NONE };
                    snap.menuBind = { VK_F1, MOD_LCTRL };
                    snap.cycleAudioBind = { VK_F1, MOD_LSHIFT };
                    resetShortcutsClicked = true;
                    configChanged = true;
                }
            }

            // --- Collapsible Section 5: Updates ---
            if (ImGui::CollapsingHeader("Updates")) {
                const UpdateInfo& updSnap = GetCachedUpdateInfo();

                ImGui::TextDisabled("Current Version: v%s", kModVersion);
                if (kIsTestBuild) {
                    ImGui::SameLine();
                    ImGui::TextColored(ImVec4(1.0f, 0.78f, 0.25f, 1.0f), "[TEST]");
                    if (!snap.customUpdateUrl.empty()) {
                        ImGui::SameLine();
                        ImGui::TextDisabled("(Custom UpdateUrl)");
                    }
                }

                if (ImGui::Checkbox("Check for Updates on Launch", &snap.checkForUpdatesOnLaunch)) configChanged = true;
                HelpMarker("Automatically checks GitHub Releases on startup and opens a prompt if a newer version is available.");

                if (ImGui::Checkbox("Keep Old Version Backups (.old)", &snap.keepOldBackups)) configChanged = true;
                HelpMarker("Saves your previous .asi and .ini as TekkenWelcomeAnnouncer_vX.Y.Z.asi.old and TekkenWelcomeAnnouncer_vX.Y.Z.ini.old when updating so you can manually revert if needed. Uncheck to automatically remove old backups on next launch.");

                const bool workerBusy = g_updateWorkerRunning.load(std::memory_order_relaxed);
                ImGui::BeginDisabled(workerBusy);
                if (ImGui::Button("Check for Updates")) {
                    StartUpdateCheckAsync(true);
                }
                ImGui::EndDisabled();

                if (updSnap.state == UpdateState::Available && !updatePopupOpen) {
                    ImGui::SameLine();
                    if (ImGui::Button("View Update")) {
                        g_updatePopupOpen.store(true, std::memory_order_relaxed);
                    }
                }

                if (!updSnap.statusMessage.empty()) {
                    if (updSnap.state == UpdateState::Error) {
                        ImGui::TextColored(ImVec4(1.0f, 0.38f, 0.38f, 1.0f), "%s", updSnap.statusMessage.c_str());
                    }
                    else if (updSnap.state == UpdateState::Installed || updSnap.state == UpdateState::Available) {
                        ImGui::TextColored(ImVec4(0.45f, 0.90f, 0.45f, 1.0f), "%s", updSnap.statusMessage.c_str());
                    }
                    else {
                        ImGui::TextDisabled("%s", updSnap.statusMessage.c_str());
                    }
                }
            }

            // --- Footer (Error state & Credits) ---
            if (resolverDone && !resolverReady) {
                ImGui::Separator();
                const std::string statusCopy = GetResolverStatusCopy();
                ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1.0f), "Error: %s", statusCopy.c_str());
            }

            ImGui::Separator();
            ImGui::TextDisabled("Created by:");
            ImGui::SameLine(0.0f, 4.0f);
            TextLink("corkgp", "https://corkgp.carrd.co/");

            // Version number in footer (right-aligned on the same row with guaranteed spacing)
            {
                char verText[32]{};
                std::snprintf(verText, sizeof(verText), kIsTestBuild ? "v%s [TEST]" : "v%s", kModVersion);
                ImGui::SameLine(0.0f, 18.0f);
                const float minX = ImGui::GetCursorPosX();
                const float verWidth = ImGui::CalcTextSize(verText).x;
                const float targetX = ImGui::GetWindowContentRegionMax().x - verWidth;
                if (targetX > minX) {
                    ImGui::SetCursorPosX(targetX);
                }
                if (kIsTestBuild) {
                    ImGui::TextColored(ImVec4(1.0f, 0.78f, 0.25f, 1.0f), "%s", verText);
                }
                else {
                    ImGui::TextDisabled("%s", verText);
                }
            }

            if (configChanged) {
                {
                    std::lock_guard<std::mutex> lock(g_cfgMutex);
                    // Preserve keybindsConfigured and any concurrent WndProc rebinds unless Reset Shortcuts was clicked
                    g_cfg.enableOnLaunch = snap.enableOnLaunch;
                    g_cfg.enableToggleKeybind = snap.enableToggleKeybind;
                    g_cfg.enableCycleAudioKeybind = snap.enableCycleAudioKeybind;
                    g_cfg.audioChoice = snap.audioChoice;
                    g_cfg.stopPreviousOnRetrigger = snap.stopPreviousOnRetrigger;
                    g_cfg.replayOnStageSelectBackout = snap.replayOnStageSelectBackout;
                    g_cfg.replayOnSideSelectBackout = snap.replayOnSideSelectBackout;
                    g_cfg.replayOnReturnFromMatch = snap.replayOnReturnFromMatch;
                    g_cfg.labelAudio1 = snap.labelAudio1;
                    g_cfg.labelAudio2 = snap.labelAudio2;
                    g_cfg.showStartupBadge = snap.showStartupBadge;
                    g_cfg.startupBadgeSeconds = snap.startupBadgeSeconds;
                    g_cfg.badgeAnchor = snap.badgeAnchor;
                    g_cfg.badgeCustomX = snap.badgeCustomX;
                    g_cfg.badgeCustomY = snap.badgeCustomY;
                    g_cfg.showStatusToast = snap.showStatusToast;
                    g_cfg.statusToastSeconds = snap.statusToastSeconds;
                    g_cfg.statusToastAnchor = snap.statusToastAnchor;
                    g_cfg.statusToastCustomX = snap.statusToastCustomX;
                    g_cfg.statusToastCustomY = snap.statusToastCustomY;
                    g_cfg.checkForUpdatesOnLaunch = snap.checkForUpdatesOnLaunch;
                    g_cfg.keepOldBackups = snap.keepOldBackups;
                    if (resetShortcutsClicked) {
                        g_cfg.toggleModBind = snap.toggleModBind;
                        g_cfg.menuBind = snap.menuBind;
                        g_cfg.cycleAudioBind = snap.cycleAudioBind;
                    }
                    else {
                        snap.toggleModBind = g_cfg.toggleModBind;
                        snap.menuBind = g_cfg.menuBind;
                        snap.cycleAudioBind = g_cfg.cycleAudioBind;
                    }
                    SyncFastConfigAtomicsLocked(g_cfg);
                }
                SaveConfig();
                s_cachedToggleBindStr = FormatKeyBind(snap.toggleModBind);
                s_cachedMenuBindStr = FormatKeyBind(snap.menuBind);
                s_cachedCycleBindStr = FormatKeyBind(snap.cycleAudioBind);
                s_cachedStatusText = BuildAnnouncerStatusText(snap, modEnabled);
                s_cachedStatusModEnabled = modEnabled;
                s_uiSnapVersion = g_cfgVersion.load(std::memory_order_acquire);
            }
        }
        ImGui::End();

        if (!open) {
            SetRebindTarget(RebindTarget::None);
            g_menuOpen.store(false, std::memory_order_relaxed);
        }
    }
}

static void EnsureWndProcHooked(HWND hwnd) {
    if (!hwnd || g_origWndProc.load(std::memory_order_acquire)) return;
    WNDPROC curProc = reinterpret_cast<WNDPROC>(GetWindowLongPtrW(hwnd, GWLP_WNDPROC));
    if (curProc && curProc != hkWndProc) {
        g_origWndProc.store(curProc, std::memory_order_release);
        SetLastError(0);
        WNDPROC prevProc = reinterpret_cast<WNDPROC>(
            SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(hkWndProc))
            );
        if (prevProc == nullptr && GetLastError() != 0) {
            // Subclassing failed; clear so a future Present can retry
            g_origWndProc.store(nullptr, std::memory_order_release);
            return;
        }
        if (prevProc && prevProc != hkWndProc) {
            g_origWndProc.store(prevProc, std::memory_order_release);
        }
    }
}

static bool InitImGuiDX12(IDXGISwapChain3* swapChain) {
    ID3D12Device* dev = g_device.load(std::memory_order_acquire);
    ID3D12CommandQueue* queue = g_commandQueue.load(std::memory_order_acquire);
    if (!dev || !queue || g_imguiInitTries >= 5) return false;

    DXGI_SWAP_CHAIN_DESC sd{};
    if (FAILED(swapChain->GetDesc(&sd)) || sd.BufferCount == 0 || !sd.OutputWindow) return false;

    HWND expectedHwnd = g_unrealHwnd.load(std::memory_order_relaxed);
    if (expectedHwnd && sd.OutputWindow != expectedHwnd) return false;

    ++g_imguiInitTries;

    g_hwnd = sd.OutputWindow;
    if (!g_peGameThreadSeen.load(std::memory_order_acquire)) {
        const DWORD hwndTid = GetWindowThreadProcessId(g_hwnd, nullptr);
        if (hwndTid != 0) {
            g_gameThreadId.store(hwndTid, std::memory_order_relaxed);
        }
    }

    D3D12_DESCRIPTOR_HEAP_DESC srvDesc{};
    srvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    srvDesc.NumDescriptors = 64;
    srvDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(dev->CreateDescriptorHeap(&srvDesc, IID_PPV_ARGS(&g_srvHeap))) || !g_srvHeap) {
        CleanupPartialImGuiInit();
        return false;
    }
    g_srvAllocator.Create(dev, g_srvHeap, 64);

    if (!CreateRenderTargets(swapChain) || g_frames.empty() || !g_frames[0].allocator) {
        CleanupPartialImGuiInit();
        return false;
    }

    if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_frames[0].allocator, nullptr, IID_PPV_ARGS(&g_cmdList))) || !g_cmdList) {
        CleanupPartialImGuiInit();
        return false;
    }
    g_cmdList->Close();

    if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence))) || !g_fence) {
        CleanupPartialImGuiInit();
        return false;
    }
    g_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_fenceEvent) {
        CleanupPartialImGuiInit();
        return false;
    }

    std::lock_guard<std::recursive_mutex> imguiLock(g_imguiMutex);
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::StyleColorsDark();
    ImGui::GetIO().IniFilename = nullptr;

    if (!ImGui_ImplWin32_Init(g_hwnd)) {
        ImGui::DestroyContext();
        CleanupPartialImGuiInit();
        return false;
    }

    ImGui_ImplDX12_InitInfo initInfo{};
    initInfo.Device = dev;
    initInfo.CommandQueue = queue;
    initInfo.NumFramesInFlight = static_cast<int>(sd.BufferCount);
    initInfo.RTVFormat = sd.BufferDesc.Format;
    initInfo.DSVFormat = DXGI_FORMAT_UNKNOWN;
    initInfo.SrvDescriptorHeap = g_srvHeap;
    initInfo.UserData = &g_srvAllocator;
    initInfo.SrvDescriptorAllocFn = [](ImGui_ImplDX12_InitInfo* info, D3D12_CPU_DESCRIPTOR_HANDLE* outCpu, D3D12_GPU_DESCRIPTOR_HANDLE* outGpu) {
        static_cast<SrvHeapAllocator*>(info->UserData)->Alloc(outCpu, outGpu);
        };
    initInfo.SrvDescriptorFreeFn = [](ImGui_ImplDX12_InitInfo* info, D3D12_CPU_DESCRIPTOR_HANDLE cpu, D3D12_GPU_DESCRIPTOR_HANDLE) {
        static_cast<SrvHeapAllocator*>(info->UserData)->Free(cpu);
        };

    if (!ImGui_ImplDX12_Init(&initInfo)) {
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        CleanupPartialImGuiInit();
        return false;
    }

    g_swapChain = swapChain;
    g_rtvFormat = sd.BufferDesc.Format;
    g_numFramesInFlight = sd.BufferCount;
    g_reinitImGui = false;
    g_imguiReady.store(true, std::memory_order_release);
    return true;
}

static void __stdcall hkExecuteCommandLists(ID3D12CommandQueue* queue, UINT numLists, ID3D12CommandList* const* lists) {
    ID3D12Device* dev = g_device.load(std::memory_order_acquire);
    if (!g_commandQueue.load(std::memory_order_acquire) && dev && queue &&
        queue->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        ID3D12Device* qDev = nullptr;
        if (SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&qDev)))) {
            bool sameDev = (qDev == dev);
            if (!sameDev) {
                IUnknown* unkA = nullptr;
                IUnknown* unkB = nullptr;
                if (SUCCEEDED(qDev->QueryInterface(IID_PPV_ARGS(&unkA))) &&
                    SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&unkB)))) {
                    sameDev = (unkA == unkB);
                }
                if (unkA) unkA->Release();
                if (unkB) unkB->Release();
            }
            if (sameDev) {
                ID3D12CommandQueue* expected = nullptr;
                if (g_commandQueue.compare_exchange_strong(expected, queue, std::memory_order_release)) {
                    queue->AddRef();
                }
            }
            qDev->Release();
        }
    }
    oExecuteCommandLists(queue, numLists, lists);
}

static HRESULT __stdcall hkResizeBuffers(IDXGISwapChain3* swapChain, UINT bufferCount, UINT width, UINT height, DXGI_FORMAT newFormat, UINT flags) {
    {
        std::lock_guard<std::recursive_mutex> lock(g_dxMutex);
        if (g_imguiReady.load(std::memory_order_acquire) && (!g_swapChain || swapChain == g_swapChain)) {
            WaitForGpuIdle();
            ReleaseRenderTargets();
            g_recreateTargets = true;
            if ((newFormat != DXGI_FORMAT_UNKNOWN && g_rtvFormat != DXGI_FORMAT_UNKNOWN && newFormat != g_rtvFormat) ||
                (bufferCount != 0 && g_numFramesInFlight != 0 && bufferCount != g_numFramesInFlight)) {
                g_reinitImGui = true;
            }
        }
    }
    return oResizeBuffers(swapChain, bufferCount, width, height, newFormat, flags);
}

static HRESULT __stdcall hkPresent(IDXGISwapChain3* swapChain, UINT syncInterval, UINT flags) {
    if ((flags & DXGI_PRESENT_TEST) != 0) {
        return oPresent(swapChain, syncInterval, flags);
    }
    HWND hwndToHook = nullptr;
    std::string urlToOpen;
    if (!g_shuttingDown.load(std::memory_order_acquire)) {
        std::lock_guard<std::recursive_mutex> lock(g_dxMutex);

        bool targetSwapChain = (!g_swapChain || swapChain == g_swapChain);
        if (!targetSwapChain && g_hwnd) {
            DXGI_SWAP_CHAIN_DESC sd{};
            if (SUCCEEDED(swapChain->GetDesc(&sd)) && sd.OutputWindow == g_hwnd) {
                // Main swapchain was recreated on UnrealWindow (e.g. display mode / HDR switch)
                WaitForGpuIdle();
                ShutdownImGuiDX12();
                g_imguiInitTries = 0;
                targetSwapChain = true;
            }
        }

        if (targetSwapChain) {
            if (!g_device.load(std::memory_order_acquire)) {
                DXGI_SWAP_CHAIN_DESC sd{};
                HWND expectedHwnd = g_unrealHwnd.load(std::memory_order_relaxed);
                if (SUCCEEDED(swapChain->GetDesc(&sd)) && (!expectedHwnd || sd.OutputWindow == expectedHwnd)) {
                    ID3D12Device* dev = nullptr;
                    if (SUCCEEDED(swapChain->GetDevice(IID_PPV_ARGS(&dev))) && dev) {
                        ID3D12Device* expectedDev = nullptr;
                        if (!g_device.compare_exchange_strong(expectedDev, dev, std::memory_order_release)) {
                            dev->Release();
                        }
                    }
                }
            }

            if (g_reinitImGui && g_imguiReady.load(std::memory_order_acquire)) {
                WaitForGpuIdle();
                ShutdownImGuiDX12();
                g_imguiInitTries = 0;
            }

            if (!g_imguiReady.load(std::memory_order_acquire)) {
                if (g_device.load(std::memory_order_acquire) && g_commandQueue.load(std::memory_order_acquire)) {
                    InitImGuiDX12(swapChain);
                }
            }
            else if (g_recreateTargets) {
                CreateRenderTargets(swapChain);
            }

            if (g_imguiReady.load(std::memory_order_acquire) && g_hwnd && !g_origWndProc.load(std::memory_order_acquire)) {
                hwndToHook = g_hwnd;
            }

            ID3D12CommandQueue* queue = g_commandQueue.load(std::memory_order_acquire);
            if (g_imguiReady.load(std::memory_order_acquire) && queue && !g_frames.empty() && g_cmdList && g_fence && g_fenceEvent) {
                const bool uiIdle =
                    !g_menuOpen.load(std::memory_order_relaxed) &&
                    !g_firstTimeSetupOpen.load(std::memory_order_relaxed) &&
                    !g_updatePopupOpen.load(std::memory_order_relaxed) &&
                    !g_wasMenuOpen &&
                    !g_wasSetupOpen &&
                    !g_wasUpdatePopupOpen &&
                    !g_toastActive &&
                    (g_badgeExpired || !g_showStartupBadgeFast.load(std::memory_order_relaxed)) &&
                    (g_statusToastSeq.load(std::memory_order_acquire) == g_lastHandledToastSeq);

                if (!uiIdle) {
                    const UINT idx = swapChain->GetCurrentBackBufferIndex();
                    if (idx < g_frames.size() && g_frames[idx].renderTarget && g_frames[idx].allocator) {
                        FrameContext& ctx = g_frames[idx];
                        // Wait on GPU fence BEFORE taking g_imguiMutex so hkWndProc never stalls on GPU waits
                        const UINT64 completedBefore = g_fence->GetCompletedValue();
                        if (completedBefore != UINT64_MAX && ctx.fenceValue != 0 && completedBefore < ctx.fenceValue) {
                            if (SUCCEEDED(g_fence->SetEventOnCompletion(ctx.fenceValue, g_fenceEvent))) {
                                WaitForSingleObject(g_fenceEvent, 2000);
                            }
                        }

                        const UINT64 completedAfter = g_fence->GetCompletedValue();
                        const bool gpuReady = (completedAfter != UINT64_MAX) &&
                            (ctx.fenceValue == 0 || completedAfter >= ctx.fenceValue);

                        bool submitted = false;
                        {
                            std::lock_guard<std::recursive_mutex> imguiLock(g_imguiMutex);
                            ImGui_ImplDX12_NewFrame();
                            ImGui_ImplWin32_NewFrame();
                            ImGui::NewFrame();

                            DrawOverlays();
                            g_imguiWantTextInput.store(ImGui::GetIO().WantTextInput, std::memory_order_relaxed);

                            ImGui::Render();
                            ImDrawData* drawData = ImGui::GetDrawData();

                            if (!g_pendingShellUrl.empty()) {
                                urlToOpen.swap(g_pendingShellUrl);
                            }

                            if (gpuReady && drawData && drawData->CmdListsCount > 0 &&
                                SUCCEEDED(ctx.allocator->Reset()) &&
                                SUCCEEDED(g_cmdList->Reset(ctx.allocator, nullptr))) {
                                D3D12_RESOURCE_BARRIER barrier{};
                                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                barrier.Transition.pResource = ctx.renderTarget;
                                barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
                                barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
                                g_cmdList->ResourceBarrier(1, &barrier);

                                g_cmdList->OMSetRenderTargets(1, &ctx.rtvHandle, FALSE, nullptr);
                                ID3D12DescriptorHeap* heaps[] = { g_srvHeap };
                                g_cmdList->SetDescriptorHeaps(1, heaps);

                                ImGui_ImplDX12_RenderDrawData(drawData, g_cmdList);

                                barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
                                barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
                                g_cmdList->ResourceBarrier(1, &barrier);
                                if (SUCCEEDED(g_cmdList->Close())) {
                                    submitted = true;
                                }
                            }
                        }

                        if (submitted) {
                            ID3D12CommandList* cmdLists[] = { g_cmdList };
                            if (oExecuteCommandLists) oExecuteCommandLists(queue, 1, cmdLists);
                            else queue->ExecuteCommandLists(1, cmdLists);

                            const UINT64 sig = ++g_fenceValue;
                            if (SUCCEEDED(queue->Signal(g_fence, sig))) {
                                ctx.fenceValue = sig;
                            }
                        }
                    }
                }
            }
        }
    }

    if (hwndToHook) {
        EnsureWndProcHooked(hwndToHook);
    }
    if (!urlToOpen.empty()) {
        OpenUrlAsync(urlToOpen);
    }

    return oPresent(swapChain, syncInterval, flags);
}

// ------------------------- Initialization -------------------------

static HANDLE OpenHookInitMutex() {
    wchar_t name[96]{};
    std::swprintf(name, sizeof(name) / sizeof(name[0]),
        L"Local\\TK8_ASI_HookInitMutex_%lu", GetCurrentProcessId());
    return CreateMutexW(nullptr, FALSE, name);
}

static void RunProcessEventRecoverySync() {
    if (g_peRecoverRunning.exchange(true, std::memory_order_acq_rel)) return;

    HWND liveHwnd = nullptr;
    DWORD liveTid = 0;
    if (FindGameWindowAndThread(&liveHwnd, &liveTid)) {
        g_unrealHwnd.store(liveHwnd, std::memory_order_relaxed);
        if (!g_peGameThreadSeen.load(std::memory_order_acquire)) {
            g_gameThreadId.store(liveTid, std::memory_order_relaxed);
        }
    }
    else {
        liveHwnd = g_unrealHwnd.load(std::memory_order_relaxed);
    }

    void* peAddr = g_peHookAddr.load(std::memory_order_acquire);
    if (liveHwnd && peAddr) {
        HANDLE hInitMutex = OpenHookInitMutex();
        if (g_peIsHost.load(std::memory_order_acquire)) {
            bool locked = false;
            if (hInitMutex) {
                const DWORD w = WaitForSingleObject(hInitMutex, 15000);
                locked = (w == WAIT_OBJECT_0 || w == WAIT_ABANDONED);
            }
            MH_STATUS enSt = MH_EnableHook(peAddr);
            if (enSt != MH_OK && enSt != MH_ERROR_ENABLED && g_peBus) {
                ProcessEventFn newOrig = nullptr;
                MH_STATUS crSt = MH_CreateHook(
                    peAddr,
                    reinterpret_cast<void*>(&SharedProcessEventDispatch),
                    reinterpret_cast<void**>(&newOrig)
                );
                if (crSt == MH_OK) {
                    if (newOrig) g_peBus->originalProcessEvent = newOrig;
                    if (MH_EnableHook(peAddr) != MH_OK) {
                        MH_RemoveHook(peAddr);
                    }
                }
            }
            if (locked) ReleaseMutex(hInitMutex);
        }
        else {
            bool isHost = false;
            MH_STATUS st = MH_OK;
            if (AttachToSharedProcessEventBus(liveHwnd, peAddr, hInitMutex, &OnWelcomeAnnouncerProcessEvent, &isHost, &st)) {
                if (isHost) g_peIsHost.store(true, std::memory_order_release);
            }
        }
        if (hInitMutex) CloseHandle(hInitMutex);
    }

    g_peRecoverRunning.store(false, std::memory_order_release);
}

static DWORD WINAPI RecoverProcessEventHookThread(LPVOID) {
    RunProcessEventRecoverySync();
    return 0;
}

static void TriggerProcessEventRecoveryAsync() {
    if (g_peRecoverRunning.load(std::memory_order_acquire)) return;
    HANDLE t = CreateThread(nullptr, 0, RecoverProcessEventHookThread, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
}

static DWORD WINAPI MainThread(LPVOID param) {
    HMODULE hModule = static_cast<HMODULE>(param);
    InitIniPath(hModule);
    LoadConfig();
    CleanupStaleUpdateFilesOnLaunch();

    g_configSaveEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (g_configSaveEvent) {
        HANDLE cfgThread = CreateThread(nullptr, 0, ConfigWriterThread, nullptr, 0, nullptr);
        if (cfgThread) CloseHandle(cfgThread);
    }

    const MH_STATUS mhInitSt = MH_Initialize();
    if (mhInitSt != MH_OK && mhInitSt != MH_ERROR_ALREADY_INITIALIZED) return 1;

    HWND gameHwnd = nullptr;
    DWORD gameTid = 0;
    while (!g_shuttingDown.load(std::memory_order_acquire) && !FindGameWindowAndThread(&gameHwnd, &gameTid)) {
        Sleep(200);
    }
    if (g_shuttingDown.load(std::memory_order_acquire)) return 0;
    g_unrealHwnd.store(gameHwnd, std::memory_order_relaxed);
    g_gameThreadId.store(gameTid, std::memory_order_relaxed);

    // Wait until UnrealWindow is visible with a real client area (avoids early-boot DX12 hook races)
    for (int wait = 0; wait < 150 && !g_shuttingDown.load(std::memory_order_acquire); ++wait) {
        RECT rc{};
        if (IsWindowVisible(gameHwnd) && GetClientRect(gameHwnd, &rc) &&
            (rc.right - rc.left) > 0 && (rc.bottom - rc.top) > 0) {
            break;
        }
        Sleep(100);
    }
    if (g_shuttingDown.load(std::memory_order_acquire)) return 0;
    if (FindGameWindowAndThread(&gameHwnd, &gameTid)) {
        g_unrealHwnd.store(gameHwnd, std::memory_order_relaxed);
        g_gameThreadId.store(gameTid, std::memory_order_relaxed);
    }

    // Wait for UE5 GObjects/FNamePool readiness before creating dummy DX12 objects or installing hooks
    void* peAddr = nullptr;
    for (int attempt = 0; attempt < 120 && !g_shuttingDown.load(std::memory_order_acquire); ++attempt) {
        if (TryResolveUnrealRuntimeSEH(&peAddr)) break;
        Sleep(250);
    }
    if (g_shuttingDown.load(std::memory_order_acquire)) return 0;

    // Brief settle window so any early-boot third-party DX12 overlay finishes hooking before kiero::init runs
    Sleep(1500);

    HANDLE hInitMutex = OpenHookInitMutex();

    bool dxHooked = false;
    for (int attempt = 0; attempt < 30 && !dxHooked && !g_shuttingDown.load(std::memory_order_acquire); ++attempt) {
        bool locked = false;
        if (hInitMutex) {
            const DWORD w = WaitForSingleObject(hInitMutex, 15000);
            locked = (w == WAIT_OBJECT_0 || w == WAIT_ABANDONED);
        }
        if (kiero::init(kiero::RenderType::D3D12) == kiero::Status::Success) {
            auto* methods = kiero::getMethodsTable();
            if (methods) {
                void* execAddr = reinterpret_cast<void*>(methods[54]);
                void* presentAddr = reinterpret_cast<void*>(methods[140]);
                void* resizeAddr = reinterpret_cast<void*>(methods[145]);

                auto hookDx = [](void* target, void* detour, void** orig) {
                    if (!target) return;
                    MH_STATUS st = MH_CreateHook(target, detour, orig);
                    if (st != MH_OK && st != MH_ERROR_ALREADY_CREATED) return;
                    MH_STATUS en = MH_EnableHook(target);
                    if (en != MH_OK && en != MH_ERROR_ENABLED && st == MH_OK) {
                        MH_RemoveHook(target);
                    }
                    };

                hookDx(execAddr, reinterpret_cast<void*>(&hkExecuteCommandLists), reinterpret_cast<void**>(&oExecuteCommandLists));
                hookDx(presentAddr, reinterpret_cast<void*>(&hkPresent), reinterpret_cast<void**>(&oPresent));
                hookDx(resizeAddr, reinterpret_cast<void*>(&hkResizeBuffers), reinterpret_cast<void**>(&oResizeBuffers));
            }
            dxHooked = true;
        }
        if (locked) ReleaseMutex(hInitMutex);
        if (!dxHooked) Sleep(500);
    }
    if (g_shuttingDown.load(std::memory_order_acquire)) {
        if (hInitMutex) CloseHandle(hInitMutex);
        return 0;
    }

    for (int wait = 0; wait < 100 && !g_imguiReady.load(std::memory_order_acquire) && !g_shuttingDown.load(std::memory_order_acquire); ++wait) {
        Sleep(100);
    }

    if (peAddr) {
        bool isHost = false;
        MH_STATUS st = MH_OK;
        if (AttachToSharedProcessEventBus(gameHwnd, peAddr, hInitMutex, &OnWelcomeAnnouncerProcessEvent, &isHost, &st)) {
            g_peHookAddr.store(peAddr, std::memory_order_release);
            g_peIsHost.store(isHost, std::memory_order_release);
            g_resolverReady.store(true, std::memory_order_release);
            char statusBuf[256]{};
            std::snprintf(
                statusBuf,
                sizeof(statusBuf),
                "OK (GObjects:%s | Names:%s | PE:%s)",
                g_gobjectsMatchedStatic ? "Static" : "AutoScan",
                g_namePool ? "FNamePool" : "SDK",
                isHost ? "SharedHost" : "SharedClient"
            );
            SetResolverStatus(statusBuf);
        }
        else {
            char statusBuf[256]{};
            std::snprintf(statusBuf, sizeof(statusBuf),
                "Failed: PE Bus (%s)", MH_StatusToString(st));
            SetResolverStatus(statusBuf);
        }
    }

    if (hInitMutex) CloseHandle(hInitMutex);
    g_resolverDone.store(true, std::memory_order_release);

    // Trigger silent GitHub Releases check on launch if enabled
    bool checkUpdatesOnLaunch = true;
    {
        std::lock_guard<std::mutex> lock(g_cfgMutex);
        checkUpdatesOnLaunch = g_cfg.checkForUpdatesOnLaunch;
    }
    if (checkUpdatesOnLaunch && !g_shuttingDown.load(std::memory_order_acquire)) {
        StartUpdateCheckAsync(false);
    }

    // Self-healing watchdog: if ProcessEvent never fired within 4s of attaching, re-sync HWND/TID & hook
    if (g_resolverReady.load(std::memory_order_acquire) && !g_shuttingDown.load(std::memory_order_acquire)) {
        Sleep(4000);
        if (!g_shuttingDown.load(std::memory_order_acquire) && !g_peGameThreadSeen.load(std::memory_order_acquire)) {
            RunProcessEventRecoverySync();
        }
    }
    return 0;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID) {
    if (ul_reason_for_call == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        HANDLE thread = CreateThread(nullptr, 0, &MainThread, hModule, 0, nullptr);
        if (thread) CloseHandle(thread);
    }
    else if (ul_reason_for_call == DLL_PROCESS_DETACH) {
        g_shuttingDown.store(true, std::memory_order_release);
        if (g_configSaveEvent) SetEvent(g_configSaveEvent);
    }
    return TRUE;
}
