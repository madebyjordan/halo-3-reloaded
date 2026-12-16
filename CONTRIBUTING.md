# Contributing to Halo 3 Reloaded

Thanks for wanting to help improve Halo 3 Reloaded! Because this project combines a native PC platform layer, an online service, and a 100% byte-matching decompilation of retail Halo 3 (2007), please read these guidelines before opening a pull request.

---

## Core Philosophy

* **Faithful 2007 defaults:** Retail Halo 3 gameplay, visuals, and feel are always the default.
* **Opt-in PC quality of life:** Modern PC ergonomics (FOV, crosshair position, modern controller aiming, raw mouse, HD text, etc.) should be **opt-in settings** in `port/sdk/runtime/port_config.{h,c}` and `port/sdk/runtime/start_menu_settings.c`, defaulting to retail behavior.
* **Cleanroom only:** Never commit copyrighted assets or proprietary files — no `.iso`, `.xex`, `.pe`, `.map`, `.pack`, `.bik`, Xbox 360 XDK headers, or MCC files. Everything in this repo must be cleanroom source and build tooling.

---

## Licensing and credit

By submitting an original contribution for inclusion in Halo 3 Reloaded, you agree to license it under section 1 of [LICENSE](LICENSE). You keep your copyright. Only submit work you have the right to contribute.

If you adapt someone else's work, identify the author, link the original commit or source in your pull request, and preserve the applicable licence and notices. Flag any separate terms so reviewers can check compatibility before merging.

## Before Starting Work

1. **Check open issues and PRs first.** Areas like `port/sdk/online/mp_bots*` and `server/` move quickly and often have active local work.
2. **Comment on an issue before starting a large change** so we can coordinate and avoid duplicate effort.
3. **Keep PRs focused.** One bug fix or feature per PR makes review and testing much faster.

---

## Code & Architecture Rules

### Editing `tu/` (decompiled game code)
* Keep edits to `tu/` as small and surgical as possible. Prefer putting PC-specific logic in `port/` and calling into it through a small header in `include/`.
* Wrap every PC-only change in `tu/` with:
  ```cpp
  #if !defined(_XBOX) || defined(__clang__)
  // PC port change
  #else
  // original retail code (when replacing an expression or branch)
  #endif
  ```
  This keeps the retail Xbox 360 PPC build untouched. Avoid using `#if defined(HALO3_64BIT)` as a substitute for the PC guard unless the code is genuinely 64-bit-only.

### Cross-ABI boundary (`PORT_MS_ABI`)
* `tu/` and `port/sdk/*/*.cpp` (except the renderer) are compiled with the **Microsoft C++ ABI** (`x86_64-pc-windows-msvc-elf` on Linux, `x86_64-pc-windows-msvc` on Windows).
* `port/sdk/*/*.c`, `port/data/`, and the renderer (`port/sdk/d3d/{vulkan,gpu,xenos,d3d12,d3d11}_*.cpp`, `port/shaders/`) are compiled with the **native host ABI** (System V on Linux, Win64 on Windows).
* Any host function called from `tu/` or MS-ABI SDK code **must** be annotated with `PORT_MS_ABI` in its C declaration and definition, and declared `extern "C" ... __cdecl` on the `tu/` side.

### Determinism, Networking & Bots
* Do not mutate deterministic simulation state (weapons, objects, physics, player state) directly from render hooks, UI code, or input/bot AI generation (`port_bot_ai_generate_action`). Bots must play through normal player inputs.
* Keep `server/` and Halo 3 Online protocol changes backwards-compatible with existing clients unless explicitly coordinated.
* Host C targets (`halo3_runtime`, `halo3_data`) compile with `-Wall -Wextra -Werror` on `x86_64` — fix all warnings.

---

## AI-Assisted Contributions

AI-assisted PRs are welcome **only if** you:
1. Follow all guidelines in this document and [`AGENTS.md`](AGENTS.md).
2. Personally review and understand every line of your diff.
3. Personally build and test the change in-game (not just compile it) before opening the PR.

---

## Building & Testing

### Full playable build (container)
Requires your own extracted retail Halo 3 disc (`default.xex`, `maps/`, `bink/`):
```bash
HALO3_DISC=/path/to/halo3-disc ./port/build/container/build.sh linux
HALO3_DISC=/path/to/halo3-disc ./port/build/container/build.sh windows
```

### Fast compile check (no disc required)
You can compile the PC runtime, data converter, renderer, SDK, and any modified `tu/` unit directly with CMake + Ninja + Clang 19+ (no retail disc needed):
```bash
cmake -S port/build -B build-ci -G Ninja \
  --toolchain "$PWD/port/build/toolchains/x86_64-linux-gnu.cmake" \
  -DHALO3_THINLTO=OFF
ninja -C build-ci halo3_runtime halo3_data halo3_gpu halo3_sdk
```

### Server smoke test
If you touch `server/`, run the end-to-end smoke test:
```bash
node server/test/smoke.js
```

---

## Pull Request Checklist

* Explain **what** changed, **why**, and **how you tested it** (platforms, input method, single-player / split-screen / online).
* For UI or rendering changes, include before/after screenshots (ideally checking 1080p/4K, 21:9, and HD Text on/off where relevant).
* Link any related issue (`Fixes #123`).
