# Tekken 8 Welcome Announcer (ASI)

A standalone, client-side C++ `.asi` mod for **Tekken 8** (loaded via Ultimate ASI Loader) that restores and plays the game's unused Character Select welcome announcer voice lines automatically when Character Select loads, complete with a real-time Dear ImGui overlay menu, rebindable shortcuts, custom `.pak` audio label support, and in-game update checking.

[![Tekken 8 Welcome Announcer Showcase](assets/preview.png)](https://www.youtube.com/watch?v=pYJt6tJa_kw)

*▶ Click the preview above or the hyperlink [here to watch the full showcase video on YouTube](https://www.youtube.com/watch?v=pYJt6tJa_kw).*

## Features

All options can be configured live in-game without restarting or requiring UE4SS.

### Audio Selection

* **Active Voice Line:** Choose which unused `SystemNarration` voice line plays when Character Select loads:

  * **Audio 1 (`1034863535.wem`):** *"Welcome to the King of Iron Fist Tournament"*

  * **Audio 2 (`877882997.wem`):** *"Welcome to the King of Iron Fist Tournament 8"*

  * **Random (50/50):** Randomly picks between Audio 1 and Audio 2 each time. *(Default)*

* **Preview & Stop:** Test the currently selected audio option immediately from the menu using **Preview Selected Audio** and **Stop**.

### Advanced & Customization

* **Replay on Stage Select Back-Out:** Replays the announcer audio when backing out from Stage Select to Character Select. *(Disabled by default)*

* **Replay on Side Select Back-Out:** Replays the announcer audio when backing out from Character Select to Side Select and confirming a side again. *(Enabled by default)*

* **Replay on Pause / Post-Match Return:** Replays the announcer audio when returning to Character Select from a match via the pause menu or post-match menu. *(Enabled by default)*

* **Stop Previous Line on Retrigger:** Fades out and stops any currently playing clip before starting a new one, preventing overlapping audio when backing out and re-selecting quickly. *(Enabled by default)*

* **Custom Audio Labels:** Rename the **Audio 1** and **Audio 2** labels in the menu (useful if you replace `1034863535.wem` or `877882997.wem` with a `.pak` audio mod), with a **Reset Default Labels** button.

### In-Game Overlay, Notifications & Updates

* **Real-Time ImGui Menu:** Configure all options live via a Dear ImGui overlay saved automatically to `TekkenWelcomeAnnouncer.ini` next to the `.asi`.

* **Customizable Notifications & Shortcuts:** Includes rebindable hotkeys (with individual enable/disable checkboxes for **Toggle Mod** and **Cycle Audio**), an optional startup confirmation badge, and an enable/disable status overlay with adjustable duration and corner or custom draggable positioning.

* **Built-In Update Checker:** Checks GitHub Releases on launch (or manually via **Check for Updates** in the **Updates** section), displays a changelog prompt when a newer version is available (reopenable anytime via **View Update**), and installs the updated `.asi` in place with optional `.old` backups (`TekkenWelcomeAnnouncer_vX.Y.Z.asi.old` and `TekkenWelcomeAnnouncer_vX.Y.Z.ini.old`) to apply on next game launch.

## Default Controls

* **Toggle Mod On/Off:** `F1`

* **Open/Close Settings Menu:** `L-Ctrl + F1`

* **Cycle Audio (`Audio 1` → `Audio 2` → `Random`):** `L-Shift + F1`

*(All shortcuts can be configured during the first-time setup prompt or rebound anytime inside the **Shortcuts** section of the overlay menu.)*

## Installation

1. Download `Ultimate-ASI-Loader-NoPDB_x64.zip` from the [Ultimate ASI Loader Releases](https://github.com/ThirteenAG/Ultimate-ASI-Loader/releases) page, extract `dinput8.dll`, and place it into your Tekken 8 Win64 binaries folder (where `Polaris-Win64-Shipping.exe` is located):

   ```

   <SteamLibrary>\steamapps\common\TEKKEN 8\Polaris\Binaries\Win64

   ```

   *(If `dinput8.dll` is already used by another mod, it can be renamed to `version.dll`, `winmm.dll`, `dsound.dll`, `dxgi.dll`, `d3d12.dll`, or `xinput1_4.dll`.)*

2. Download the latest `TekkenWelcomeAnnouncer.asi` from the **Releases** page and place it in the same `Win64` folder (or a `scripts` / `plugins` subfolder supported by Ultimate ASI Loader).

3. Launch **Tekken 8**. On first launch, follow the shortcut setup prompt and press your configured menu shortcut (default `L-Ctrl + F1`) anytime to customize your voice line, replay behavior, or shortcuts.

## Notes

* **Client-Side Only:** All audio playback and overlay settings apply locally on your client only.

* **Works Across All Modes:** Triggers directly on Character Select entry, so it works uniformly in local **PvP (1P vs 2P)**, **VS CPU**, **Practice**, **Quick Match**, and other modes.

* **Default Startup State:** **Enable Mod on Launch** is enabled by default with **Random (50/50)** selected, so the announcer plays automatically as soon as you enter Character Select.

* **Update Checker Network Requests:** When **Check for Updates on Launch** is enabled (default), Tekken 8 Welcome Announcer makes a single HTTPS GET request via Windows WinHTTP to `api.github.com` on startup to check for newer releases. You can disable automatic checks anytime under **Updates** in the overlay menu.

## Uninstallation

1. Delete `TekkenWelcomeAnnouncer.asi` and the auto-generated `TekkenWelcomeAnnouncer.ini` from your `Win64` (or `scripts` / `plugins`) folder.

2. Only remove `dinput8.dll` (or your renamed ASI loader DLL) if you do not have any other ASI mods installed.

## Building from Source

### Prerequisites

* [**Visual Studio 2022 or newer**](https://visualstudio.microsoft.com/downloads/) with the **Desktop development with C++** workload (`v143` toolset, Windows 10/11 SDK, **C++20** or newer — includes standard Windows SDK import libraries such as `d3d12.lib`, `dxgi.lib`, `shell32.lib`, and `winhttp.lib`, which are linked automatically via `#pragma comment(lib, ...)`)

* [**Dumper-7**](https://github.com/Encryqed/Dumper-7) (to generate your own `CppSDK` headers for Tekken 8)

### Required Third-Party Dependencies

Place the following libraries in your project's include/library paths:

1. [**MinHook**](https://github.com/TsudaKageyu/minhook) — API hooking (`MinHook.h` + `src/buffer.c`, `src/hook.c`, `src/trampoline.c`, `src/hde/hde64.c` or compiled `.lib`)

2. [**kiero**](https://github.com/Rebzzel/kiero) — DirectX 12 swapchain/command queue hooking (`kiero.h`, `kiero.cpp` with `KIERO_INCLUDE_D3D12` enabled)

3. [**Dear ImGui**](https://github.com/ocornut/imgui) — Overlay UI (`imgui.h`, `imgui*.cpp`, `backends/imgui_impl_win32.*`, `backends/imgui_impl_dx12.*`)

4. **Tekken 8 `CppSDK`** — Generate via Dumper-7 and place at `CppSDK/SDK/` (`Basic.hpp`, `CoreUObject_classes.hpp`, `Engine_classes.hpp`, `AkAudio_classes.hpp`, `Polaris_classes.hpp`, plus `Basic.cpp`, `CoreUObject_functions.cpp`, `Engine_functions.cpp`, `AkAudio_functions.cpp`, and `Polaris_functions.cpp`)

### Build Steps

1. Create a new **Dynamic-Link Library (DLL)** project in **Visual Studio 2022 or newer** and add `dllmain.cpp` along with the required dependency source files (`kiero.cpp`, MinHook `.c` files, ImGui `.cpp` files, and the 5 `CppSDK/SDK/` `.cpp` files listed above).

2. Add the include and library paths for `MinHook`, `kiero`, `Dear ImGui` (including its `backends/` folder so `imgui_impl_win32.h` and `imgui_impl_dx12.h` resolve directly), and `CppSDK` in **Project Properties -> C/C++ -> General -> Additional Include Directories** and **Linker -> General -> Additional Library Directories**.

3. Under **C/C++ -> Preprocessor -> Preprocessor Definitions**, include `NOMINMAX` and `NDEBUG` *(do not add `WIN32_LEAN_AND_MEAN` to Project Properties; it is safely guarded inside `dllmain.cpp`)*.

4. Under **C/C++ -> Language**, set **C++ Language Standard** to **ISO C++20 Standard (`/std:c++20`)** (or newer).

5. Set the build configuration to **Release** and platform to **x64**.

6. Under **Configuration Properties -> General**, verify **Configuration Type** is **Dynamic Library (.dll)** and set **Target Extension** to `.asi`.

7. Press `Ctrl + Shift + B` to build `TekkenWelcomeAnnouncer.asi`.

## Other Tekken 8 ASI Mods

* [**Tekken 8 Custom Player Title (ASI)**](https://github.com/corkgp/TK8-CustomTitle-ASI) — Customize P1 and P2 player titles in real time with up to 32 saved presets.

* [**Tekken 8 HUD Disabler (ASI)**](https://github.com/corkgp/TK8-HudDisabler-ASI) — Hide Battle HUD, Loading Screen, Character Select, and Post-Match UI elements in real time.

* [**Tekken 8 Tranquility (ASI)**](https://github.com/corkgp/TK8-Tranquility-ASI) — Hide player names, ranks, title plates, Tekken Prowess, win streaks, and post-match rank UI.

## Credits

* [**corkgp**](https://corkgp.carrd.co/) — Standalone C++ ASI mod, Character Select/Screen flow hooking, and ImGui menu *(built with AI assistance and tested in-game)*
