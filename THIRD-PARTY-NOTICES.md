# Third-party code

GT6 Native includes the following code from other projects. Each keeps its own licence, given in its files or folder.

| Component | Where | Licence |
|---|---|---|
| ATRAC3plus decoder from [FFmpeg](https://ffmpeg.org/) | `runtime/third_party/atrac3plus/` | GNU LGPL 2.1 or later |
| Vulkan headers ([Khronos](https://github.com/KhronosGroup/Vulkan-Headers)) | `runtime/third_party/vulkan/`, `runtime/third_party/vk_video/` | Apache-2.0 OR MIT |
| [volk](https://github.com/zeux/volk) | `runtime/third_party/volk.h`, `volk.c` | MIT |
| AMD FidelityFX SDK API headers | `runtime/third_party/ffx/` | MIT |
| [glslang](https://github.com/KhronosGroup/glslang) | `third_party/glslang/` | BSD-3-Clause and others, see `third_party/glslang/LICENSE.txt` |
| [Michroma](https://github.com/googlefonts/Michroma-font) font, Copyright 2011 The Michroma Project Authors (built into the launcher) | `launcher/fonts/` | SIL Open Font License 1.1, see `launcher/fonts/Michroma-OFL.txt` |

The AMD FidelityFX runtime DLLs (`amd_fidelityfx_loader_vk.dll`, `amd_fidelityfx_upscaler_vk.dll`) are not in this repository. They come from AMD's FidelityFX SDK under its own licence.
