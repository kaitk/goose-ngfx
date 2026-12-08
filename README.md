# goose-ngfx

Graphics for [Goose](https://github.com/aardappel/goose) programs on Sebastian Aaltonen's
[NoGraphicsAPI](https://github.com/sebbbi/NoGraphicsAPI): a small API over Metal 4 and
Vulkan 1.4 with no bindings, no resource states, and GPU pointers in place of
descriptors. Shaders are [Slang](https://github.com/shader-slang/slang).

ngfx is a Goose package. It draws into a native window the program gives it, usually
Goose gfx's opened `WINDOW_ONLY`, whose input, events, and time the program keeps using.
It keeps gfx's screen, textures, and read-back, and draws the way NoGraphicsAPI does: a
draw takes the GPU address of a root struct the program fills, and shaders fetch their
own vertices through pointers. It links no SDL of its own. Four of
Goose's samples are ported to it: a spinning cube, a ui to-do list, Mini Minecraft, and
Mini Doom.

This repository is a library for Goose, not a change to Goose. It
started as `ngfx` in a Goose fork. It moved out because Goose keeps its toolchain
light: its graphics compile GLSL in-process, with no Vulkan SDK or external shader
compiler, and ngfx needs both. Gaps found in Goose go to
[docs/goose-findings.md](docs/goose-findings.md), not into a Goose patch.

## Use it

Declare the package in your program's root file, and import it:

```goose
import vec;
import ngfx from "github.com/kaitk/goose-ngfx@v0.5.0";
import gfx from "github.com/kaitk/goose_gfx@main";      // gfx with WINDOW_ONLY

fn main() {
    guard gfx::open("Hello, ngfx", 640, 480, gfx::WINDOW_ONLY) else { abort(gfx::error()); }
    let size = gfx::screen_size();
    guard ngfx::open(gfx::native_window(), size.x, size.y, 0) else { abort(ngfx::error()); }
    while gfx::frame() {
        ngfx::resize(gfx::screen_size());
        ngfx::begin_screen(float4 { 0.1, 0.2, 0.3, 1.0 });
        ngfx::end_pass();
        gfx::presented(ngfx::present());
    }
}
```

gfx's `WINDOW_ONLY` opens the window with no GPU device of its own, and runs input,
events, time, and the wait of an idle program; ngfx presents, and tells gfx whether it
did. A program that draws only when something changed also draws when
`gfx::needs_present()` says the window was exposed or resized: ngfx draws straight into
the window's image and keeps no copy to show again. Goose's own gfx doesn't have `WINDOW_ONLY` yet, so a program takes gfx from
`kaitk/goose_gfx`'s `main` until it does.

`goose hello.goose` runs it in the compiler's process; `goose build hello.goose` makes an
executable. The first time, the compiler fetches the package with its submodules into
`~/.goose` and builds its native part with CMake, which takes a few minutes. The machine
needs what that build needs, and slangc 2026.18.2 or later, named by `NGFX_SLANGC`
unless it's first on `PATH`:

- macOS 26: Xcode 26 with its Metal toolchain, and CMake.
- Windows: Visual Studio 2026 Build Tools and the Vulkan SDK.

[docs/development.md](docs/development.md) has the details. `import ngfx.ngfx_ui;` draws
Goose's `ui` through ngfx ([docs/api.md](docs/api.md#ngfx_ui)).

## Status

Version 0.5.0: the API may still change. Built and tested on macOS 26 with Metal 4 (M1
Pro) at Goose v2026.4 and NoGraphicsAPI's earlier `ngfx` branch, not yet at the pins
below: the API check, every test, and every sample pass, run in the compiler and built.
iOS 26 runs on an iPhone 13 mini (A15), in Draughts; iPadOS builds the same and is
untried. On Windows with Vulkan (RTX 4090), at the pins below on 2026-12-08, the API
check, every test, and every sample pass, also under the validation layer. On Linux,
ngfx presents on Wayland, or on X11 where there is none (`open`'s display and kind), and
needs a GPU whose Vulkan driver has `VK_EXT_descriptor_heap` (Mesa RADV 26.2 or later, or
NVIDIA's): at the earlier pins every test and sample passed on an RX 6800 (RADV, Mesa
26.2.4), and the samples presented in a window under GNOME 50, on Wayland and through
XWayland ([docs/development.md](docs/development.md#linux)).

## Layout

```text
ngfx.goose      the package's entry, namespace ngfx
ngfx_ui.goose   import ngfx.ngfx_ui: Goose's ui drawn through ngfx
ngfx.build      the sidecar: the CMake target ngfx is the native part
CMakeLists.txt  the native part: NoGraphicsAPI, the layer, and its shaders
native/         the C and C++ layer the modules' extern fns call, and its own shaders
samples/        cube, ui_todo, mini_minecraft, mini_doom, with expected output
test/           one program per test, with expected output in test/expected/
scripts/        run_tests.py and api_check.py
docs/           the API, the design, development setup, and the Goose findings log
third_party/    NoGraphicsAPI, as a submodule (the kaitk fork), and stb's image headers
```

The samples and tests declare the package from this checkout, `import ngfx from "../";`,
so they run against the working tree.

## Quick start

Each of these builds the Goose compiler at the pin below, gets slangc, runs the tests,
and plays Mini Minecraft ([docs/development.md](docs/development.md)).

### macOS

With Xcode 26 and its Metal toolchain (`xcodebuild -downloadComponent MetalToolchain`),
and CMake (`brew install cmake`), on Apple silicon:

```sh
git clone https://github.com/aardappel/goose.git
git -C goose checkout v2026.6
cmake -S goose -B goose/build -DCMAKE_BUILD_TYPE=Release
cmake --build goose/build -j
export GOOSE=$PWD/goose/build/goose

mkdir slang
curl -sSfL https://github.com/shader-slang/slang/releases/download/v2026.18.3/slang-2026.18.3-macos-aarch64.tar.gz | tar -xz -C slang
export NGFX_SLANGC=$PWD/slang/bin/slangc

git clone --recursive https://github.com/kaitk/goose-ngfx.git
cd goose-ngfx
python3 scripts/run_tests.py
cd samples && $GOOSE mini_minecraft.goose
```

### Windows

With Visual Studio 2026 Build Tools and the Vulkan SDK, in a Developer PowerShell for
VS 2026, which puts the Build Tools' CMake on `PATH`:

```powershell
git clone https://github.com/aardappel/goose.git
git -C goose checkout v2026.6
cmake -S goose -B goose\build -G "Visual Studio 18 2026"
cmake --build goose\build --config Release
$env:GOOSE = "$PWD\goose\build\Release\goose.exe"

mkdir slang
curl.exe -sSfL https://github.com/shader-slang/slang/releases/download/v2026.18.3/slang-2026.18.3-windows-x86_64.tar.gz | tar -xz -C slang
$env:NGFX_SLANGC = "$PWD\slang\bin\slangc.exe"

git clone --recursive https://github.com/kaitk/goose-ngfx.git
cd goose-ngfx
python scripts/run_tests.py
cd samples; & $env:GOOSE mini_minecraft.goose
```

## Docs

- [docs/api.md](docs/api.md): what `ngfx` and `ngfx_ui` offer, and how they differ from
  Goose's gfx. The header of `ngfx.goose` is the reference.
- [docs/design.md](docs/design.md): why the package is shaped as it is.
- [docs/development.md](docs/development.md): toolchain, how a program is built, tests,
  and moving the pins.
- [docs/goose-findings.md](docs/goose-findings.md): what Goose lacks for a library like
  this one.

## Pins

| What | Pin | Why |
|---|---|---|
| Goose | `aardappel/goose` `v2026.6` (`052dc6f`, 2026-12-07): the compiler tested with | The language, the package system, and the runtime ABI change often |
| NoGraphicsAPI | `kaitk/NoGraphicsAPI` `ngfx-petafab`, `1ef5e4b`: `sebbbi/NoGraphicsAPI` `petafab` (`ee7545d`, 2026-12-07) with the changes below | Its API is young and changes without notice; the fork holds what ngfx needs before upstream has it |

What the fork adds to upstream, each a branch of its own
([design](docs/design.md#what-it-is)):

| Branch | What | Why |
|---|---|---|
| `astc-6x6` | ASTC 6 × 6 formats | The block size Draughts' photographs use; upstream has 4 × 4 only |
| `msaa` | 4x multisampling: sample counts on textures and pipelines, transient targets (memoryless on Metal), and a pass's resolve | Upstream has no multisampling; `TextureDesc.samples` and `PassDesc.resolve` need it |
| `below-26` | Builds below macOS and iOS 26, where `create_device` fails | A program can fall back to another renderer on older systems; upstream needs 26 to build |
| `metal-root-hint` | No `__builtin_assume` on a Metal root's address (upstream pull request 23) | With it Apple's compiler shades every sample of a multisampled pipeline |

Upstream's `petafab` now has what the fork's `vsync-option` and `linux-presentation`
added, as `DeviceDesc::vsync` with `set_swapchain_vsync`, and `LinuxWindow`.

Move a pin in its own commit, with the test results that still hold
([docs/development.md](docs/development.md#move-the-pins)).

## License

Apache 2.0, as Goose, from which the platform half of the layer and the samples come.
NoGraphicsAPI is MIT. `samples/data/` holds Goose's copies of the Freedoom E1M1 WAD
(BSD) and Roboto (Apache 2.0).
