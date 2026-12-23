Third-party software in the Windows zip
=======================================

The .hack//Recompilation programs are licensed under the GNU GPL 3.0 (LICENSE, next to this
folder). Their source code is at https://github.com/Ayrtoo/dothack-recomp, including the
PS2Recomp runtime in extern/PS2Recomp (its license is PS2Recomp.txt here).

Built into the game programs:

  raylib 5.5                    raylib.txt           https://github.com/raysan5/raylib
  GLFW (inside raylib)          glfw.txt             https://github.com/glfw/glfw
  Dear ImGui 1.92.7             imgui.txt            https://github.com/ocornut/imgui
  rlImGui                       rlImGui.txt          https://github.com/raylib-extras/rlImGui
  volk 1.4.350.1                volk.txt             https://github.com/zeux/volk
  Vulkan-Headers 1.4.350.1      Vulkan-Headers.txt   https://github.com/KhronosGroup/Vulkan-Headers

DLL files, from the "lgpl-amd64-shared" build n7.1-241205 of
https://github.com/System233/ffmpeg-msvc-prebuilt, unchanged. That project has the build scripts
and patches, and its tag n7.1-241205 names the exact source of each library:

  FFmpeg 7.1 (LGPL 2.1+)        FFmpeg-LGPL-2.1.txt
      https://github.com/FFmpeg/FFmpeg/tree/b08d7969c550a804a59511c7b83f2dd8cc0499b8
      av*.dll, swresample-5.dll, swscale-8.dll
  FriBidi (LGPL 2.1+)           fribidi-LGPL-2.1.txt
      https://github.com/fribidi/fribidi/tree/68162babff4f39c4e2dc164a5e825af93bda9983
      inside FFmpeg's avfilter-10.dll, with libass
  libass                        libass.txt           https://github.com/libass/libass
  libvpx                        libvpx.txt           https://github.com/webmproject/libvpx
  SDL2                          SDL2.txt             https://github.com/libsdl-org/SDL
  FreeType                      freetype-FTL.txt     https://freetype.org
  HarfBuzz                      harfbuzz.txt         https://github.com/harfbuzz/harfbuzz
  libjxl                        libjxl.txt, libjxl-PATENTS.txt
                                                     https://github.com/libjxl/libjxl
  Highway, skcms (in libjxl)    highway.txt, skcms.txt
                                                     https://github.com/google/highway
                                                     https://skia.googlesource.com/skcms
  Brotli                        brotli.txt           https://github.com/google/brotli
  libwebp                       libwebp.txt          https://github.com/webmproject/libwebp
  OpenEXR, Imath                openexr.txt, Imath.txt
                                                     https://github.com/AcademySoftwareFoundation/openexr
                                                     https://github.com/AcademySoftwareFoundation/Imath
  libdeflate (in OpenEXR)       libdeflate.txt       https://github.com/ebiggers/libdeflate
  zlib                          zlib.txt             https://zlib.net

Portions of this software are copyright (c) 2024 The FreeType Project (https://freetype.org).
All rights reserved.

concrt140.dll, msvcp140*.dll, vccorlib140.dll and vcruntime140*.dll are Microsoft's Visual C++
runtime, passed on under the Visual Studio license terms for redistributable files.
