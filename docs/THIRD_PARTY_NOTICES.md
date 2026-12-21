# Third-party notices

Zydis, Zycore, and AsmJit are build-time dependencies added through CMake FetchContent. stb_image is vendored as a single header. Copies of the fetched projects' complete license notices are included under [`third_party/licenses`](../third_party/licenses) and are not modified by LayraPS5; stb_image's notice is retained at the end of its header. Vulkan is consumed from the installed Vulkan SDK (`find_package(Vulkan REQUIRED)`), not vendored into this repository.

| Project | Pinned source | License | License file |
|---|---|---|---|
| Zydis | `a2278f1d254e492f6a6b39f6cb5d1f5d515659dc` (v4.1.1) | MIT | `LICENSE` in the fetched Zydis source |
| Zycore | `0b2432ced0884fd152b471d97ecf0258ff4d859f` (Zydis submodule) | MIT | `LICENSE` in the fetched Zycore source |
| AsmJit | `c5e044a02494a0f01c2399940b7cd50e59880d67` | Zlib | `LICENSE.md` in the fetched AsmJit source |
| stb_image | `6b5799bae8a1fe3792691ef4b72ae26434c3e799` (v2.34, vendored `lib/stb/stb_image.h`) | Public domain (MIT alternative) | Full notice at the end of `lib/stb/stb_image.h` |
| Vulkan SDK / loader | Installed SDK `1.4.350.0`; host loader `1.4.357` | Apache-2.0 (Vulkan-Headers/Loader) | Installed SDK licenses; not redistributed |
| SharpEmu reference facts | Local reference snapshot `ef7390c6e92062ff20ef18dd5c1421b3602d2b52` | GPL-2.0-or-later | `G:/MyProjects/References/SharpEmu` |

Upstream project references: [Zydis](https://github.com/zyantific/zydis), [Zycore](https://github.com/zyantific/zycore-c), [AsmJit](https://github.com/asmjit/asmjit), and [stb](https://github.com/nothings/stb).

`stb_image` is compiled into the shell (`src/gui/image_loader.cpp`) to decode a title's own PNG/JPEG artwork at runtime. No game artwork, fonts, logos, or other Sony assets are distributed with LayraPS5; the only image fixture is a synthetic 2x2 PNG used by the decoder test.

The AGC packet/register layout and GFX10 shader encoding facts in `src/core/gpu/` are adapted from the SharpEmu reference project (`GpuCommands/PacketHeader.cs`, `RegisterOffsets.cs`, `GcnShaderDecoder.cs`, and the Gen5 IR/translator tests), which is GPL-2.0-or-later. The C++ decoder, IR, translator, SPIR-V emitter, Vulkan path and tests are Layra's own implementation, not copied reference source; file headers cite the reference files and retain the GPL-2.0-or-later notice.

Cycle 4 adds cross-checks against the same SharpEmu snapshot for three exception-handler NIDs and pthread
synchronization identities. The Layra exception-delivery ABI is synthetic and does not copy SharpEmu code. Cycle 5
adds no new third-party dependency: the UBO/SRD/compute/MRT work, exact fault-context recovery and target/docs
updates are original Layra code under GPL-2.0-or-later. The GUI continues to use the repository's existing SDL3 and
Dear ImGui copies; their notices remain with those copies. No Sony or game asset is distributed.
