# Workspace Guidelines for Xash-Stable & RayTracedGL1

## Project Overview
This is a heavily modified ray-traced Half-Life 1 engine combining:
- **xash-rt**: Modified Xash3D-FWGS engine with OpenGL renderer integration for ray tracing
- **RayTracedGL1**: Custom path traced renderer library with Vulkan backend
- **Key Technologies**: FSR3 (upscaling + frame generation), NRD denoiser, ReSTIR sampling, A-SVGF denoising

## Core Rules

1. **NO COMMENTS**: Do not add code comments to source files.

2. **ROOT-CAUSE PROBLEM SOLVING ONLY**:
   - **NEVER use workarounds, temporary hacks, or band-aid fixes.**
   - Always trace bugs back to their fundamental source in the engine or rendering pipeline.
   - Find the real underlying cause and fix it properly.

3. **MINIMAL & STRICTLY NECESSARY CODE CHANGES**:
   - Be extra cautious with any code additions, modifications, or removals.
   - Before editing or deleting existing logic, verify if the change is strictly required.
   - Do not make unnecessary code churn, unintended formatting alterations, or unneeded refactoring.

4. **HUMAN-LIKE ENGINEERING STANDARDS & CODE STYLE**:
   - **Match Local Codebase Conventions**: Adhere strictly to established C++/C formatting, indentation, variable naming (camelCase vs snake_case), and brace styles in `xash-rt` or `RayTracedGL1`.
   - **No Over-Engineering or Abstraction Bloat**: Write practical, straightforward code. Do not introduce unnecessary design patterns, factory classes, or complex wrappers where a simple function call works.
   - **Header Hygiene**: Avoid unnecessary `#include` directives in headers to prevent compilation cascades. Use forward declarations whenever possible and keep includes in `.cpp` files.
   - **Vulkan / Shader Synchronization**: Ensure descriptor set layouts, push constants, and struct memory alignments match perfectly between host C++ code and GLSL SPIR-V compute shaders.
   - **Natural Commit Messages**: Use clean, developer-style commit messages instead of verbose, generic AI explanations.

## Build & Engine Configurations

- **SDL2 Location**: `SDL2_VC` in root of `xash-rt` (or specify via `-s <path>`)
- **Configure Command**:
  ```powershell
  cd C:\Users\David\Xash-Stable\xash-rt
  python waf configure --enable-raytracing -8 --enable-lto --enable-poly-opt -T Release
  ```
- **xash-rt Build**: `python waf build` (or `python waf --targets=ref_gl build` for renderer only)
- **RayTracedGL1 Shaders**: Run `python GenerateShaders.py` inside `RayTracedGL1/Source/Shaders/`
- **RayTracedGL1 Build**: Run `& "C:/Program Files/Microsoft Visual Studio/18/Community/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe" --build Build/x64-Release --config Release --parallel` inside `RayTracedGL1/`
- **Submodules**: `3rdparty/mainui` is a custom fork (`https://github.com/boofiboi/mainui`) and must remain pinned to the user's fork
- **Ray Tracing Studio Models**: Under `XASH_RAYTRACING`, `r_studio_drawelements` must remain disabled (0) so studio models use immediate-mode geometry interception

## Project Structure Insights

### xash-rt (Engine)
- Fork of xash3d-fwgs, synced to upstream for wider mod compatibility (including CS 1.6)
- Modified OpenGL renderer integrates with RayTracedGL1
- Uses Python WAF build system
- Must be built in regular command prompt (NOT VS Developer Command Prompt)
- Immediate-mode geometry capture for studio models in ray tracing mode

### RayTracedGL1 (Ray Tracing Library)
- Vulkan-based path tracing renderer
- Implements ReSTIR, ReSTIR GI for sample reuse
- NRD (NVIDIA Real-time Denoiser) replacing original A-SVGF
- FSR3 support including frame generation
- Custom water color/density support via texture metadata
- Uses CMake build system
- Requires FSR3 SDK extracted to `Source/FSR3`
- Shader hot-reloading support for development
- Blue noise textures required at runtime
- Texture overriding system for PBR materials (.ktx2 format)

### Key Dependencies
- **Vulkan SDK**: Required, must be in PATH
- **Python 3.11+**: For shader generation and build scripts
- **Visual Studio 2022**: C++ desktop workload (note: README says 2026, likely typo)
- **FSR3 SDK 1.1**: Third-party AMD upscaling/frame generation
- **NRD**: NVIDIA denoiser library
- **NRI**: NVIDIA rendering interface abstraction

### Architecture Notes
- Engine captures OpenGL immediate-mode geometry calls
- Geometry forwarded to RayTracedGL1 for path traced rendering
- Vulkan descriptor sets and GLSL shaders must stay synchronized
- SPIR-V compiled shaders (.comp.spv files) deployed to runtime directory
- Custom texture metadata system (textures.json) for material properties

### Common Pitfalls to Avoid
- Never commit assistant metadata files
- Don't add comments to code
- Don't use workarounds or temporary fixes
- Don't guess at root causes when debugging
- Don't add unnecessary includes in headers
- Ensure Vulkan/shader struct alignment matches exactly
- Don't enable r_studio_drawelements under XASH_RAYTRACING
- Build xash-rt in regular command prompt, not VS prompt

## Deep Technical Insights

### Code Architecture Details

**xash-rt OpenGL Interception Layer** (`ref/gl/`):
- `gl_opengl.c` (~3600 lines): Main OpenGL initialization and RTGL1 instance creation
- `gl_rmain.c`: Core rendering loop, FSR3 upscale mode switching, vintage effect configuration
- `gl_studio.c`: Studio model (player/NPC models) rendering with immediate-mode geometry capture
- `gl_rsurf.c`: BSP surface rendering (world geometry)
- `gl_beams.c`: Beam effect rendering (lasers, lightning)
- The engine uses `#if XASH_RAYTRACING` conditionals throughout to toggle between classic OpenGL and ray tracing paths
- Global `rg_instance` (RgInstance type) is the main interface handle to RTGL1
- Geometry is intercepted from OpenGL immediate-mode calls (glBegin/glVertex/glEnd) and forwarded to RTGL1 API

**RayTracedGL1 Core Architecture** (`Source/`):
- **~42k lines of C++ code** across ~170 source files
- `VulkanDevice.cpp/h`: Main device management, initialization, frame submission
- `DrawFrameInfo.h`: Frame submission API with nested parameter structs for resolution, illumination, volumetrics, bloom, tonemapping
- `PathTracer.cpp/h`: Ray tracing pipeline management
- `ASManager.cpp/h`: Acceleration structure building and management (BLAS/TLAS)
- `TextureManager.cpp/h`: Texture upload, override system (.ktx2 format)
- `TextureMeta.cpp/h`: JSON-based texture metadata (`textures.json`) for material properties, water colors, etc.
- `Denoiser.cpp/h`: NRD integration
- `UpscalerFSR3.cpp/h`: AMD FSR3 upscaling integration
- `FrameGeneratorFSR3.cpp/h`: AMD FSR3 frame generation integration
- `Bloom.cpp/h`: HDR bloom implementation (recently modified Sep 25)
- `Framebuffers.cpp/h`: Render target management
- `ShaderManager.cpp/h`: SPIR-V shader loading with hot-reload support

**Shader Pipeline** (`Source/Shaders/`):
- **Ray generation shaders** (.rgen): `RtRaygenPrimary.rgen`, `RtRaygenDirect.rgen`, `RtRaygenReflRefr.rgen`, `RtVolumetric.rgen`, etc.
- **Miss shaders** (.rmiss): `RtMiss.rmiss`, `RtMissShadowCheck.rmiss`
- **Compute shaders** (.comp): Denoising (SVGF/NRD), bloom, tonemapping, checkerboard, light grid, etc.
- `GenerateShaders.py`: Shader compilation script with dependency tracking and caching
- Compiles to SPIR-V (.comp.spv files) deployed to runtime `rt/shaders/` directory
- Shader hot-reload: Set `RgStartFrameInfo::requestShaderReload=true` to reload shaders without restart

### Critical Integration Points

**xash-rt → RTGL1 API Flow**:
1. Engine calls `rgCreateInstance()` with `RgInstanceCreateInfo` during GL initialization
2. Each frame: `rgStartFrame()` with camera/viewport params
3. Geometry submission: `rgUploadGeometry()` for triangles (world, models, effects)
4. Frame rendering: `rgDrawFrame()` with nested params (resolution, illumination, bloom, tonemapping)
5. Present to swapchain

**FSR3 Integration**:
- Upscale modes: Quality/Balanced/Performance/Ultra Performance
- Frame generation toggle via `enableFrameGeneration` flag in `RgDrawFrameRenderResolutionParams`
- Vintage effects (low-res rendering at 200p/480p) mutually exclusive with FSR3
- Availability checked at runtime: `rgUtilIsUpscaleTechniqueAvailable()`, `rgUtilIsFrameGenerationAvailable()`
- Sharpening: CAS (Contrast Adaptive Sharpening) or naive, configured per-frame

**NRD Denoiser**:
- Replaces original A-SVGF Atrous filter
- Prepass shader: `CmNrdPrepass.comp` prepares inputs
- Postprocess shader: `CmNrdPostprocess.comp` applies denoised result
- Denoiser.cpp manages NRD library integration

**Texture Override System**:
- JSON metadata in `rt/data/textures.json`
- Custom properties: `isWater`, `waterColor`, `waterDensity` for water rendering
- KTX2 compressed textures in `rt/mat/` override original engine textures
- Suffixes: `_n` for normal maps, `_r` for roughness, `_m` for metallic, base name for albedo


### Build System Gotchas

**xash-rt WAF**:
- Must run in **regular command prompt**, not VS Developer Command Prompt (Python path issues)
- `--enable-raytracing` flag required to enable XASH_RAYTRACING define
- `-8` flag for 64-bit build
- `--enable-lto --enable-poly-opt` for optimization
- `-T Release` for release configuration
- Targets like `--targets=ref_gl` to build only the renderer DLL

**RayTracedGL1 CMake**:
- Requires FSR3 SDK manually extracted to `Source/FSR3` (not in repo)
- CMake options: `RG_WITH_NRD=ON`, `RG_WITH_AMD_FSR3=ON`, `RG_WITH_SHADERS=ON`
- Shader compilation happens during CMake build via `GenerateShaders.py`
- AVX2 build for performance
- Output: `RayTracedGL1.dll`, `NRI.dll`, `amd_fidelityfx_vk.dll`, shader `.spv` files

### Performance Considerations
- ReSTIR/ReSTIR GI for light sampling reuse across frames
- Checkerboard rendering option for performance (`CmCheckerboard.comp`)
- Multiple upscale quality presets
- Volumetric lighting can be toggled
- SVGF temporal accumulation for stable denoising

### Debug Capabilities
- `DebugWindows.cpp`: ImGui debug UI
- `DebugPrint.h`: Message severity levels (VERBOSE/INFO/WARNING/ERROR)
- Vulkan validation layers support
- RenderDoc integration mentioned in build
- Shader hot-reload for iteration
- GLTF export capability (`GltfExporter.cpp`) for debugging scene geometry

### Memory Management
- VMA (Vulkan Memory Allocator) integration in `Vma/` directory
- Custom `MemoryAllocator.cpp` wrapper
- `AutoBuffer`, `ScratchBuffer`, `ScratchImmediate` for temporary allocations

### Submodules & Dependencies
- `3rdparty/mainui`: Custom fork (https://github.com/boofiboi/mainui) - DO NOT UPDATE
- `hlsdk-portable`: Half-Life SDK for client/server DLLs
- cgltf: glTF file I/O
- glaze: JSON parsing
- imgui: Debug UI
- SDL2_VC: Windowing/input (in xash-rt root)
