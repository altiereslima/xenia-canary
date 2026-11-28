# src/xenia/lr/CMakeLists.txt - xenia_lr.exe, the libretro bridge's run
# (no window, no sound device; xbox360_libretro.dll starts it).
add_executable(xenia-lr)
set_target_properties(xenia-lr PROPERTIES OUTPUT_NAME "xenia_lr")
target_sources(xenia-lr PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/xenia_lr_main.cc
  ${PROJECT_SOURCE_DIR}/src/xenia/base/console_app_main_win.cc
  ${PROJECT_SOURCE_DIR}/src/xenia/base/main_init_win.cc
  ${PROJECT_SOURCE_DIR}/src/xenia/base/app_win32.manifest
)
if(XE_TARGET_X86_64)
  set_source_files_properties(
    ${PROJECT_SOURCE_DIR}/src/xenia/base/main_init_win.cc
    PROPERTIES COMPILE_OPTIONS "/arch:SSE2"
  )
endif()
target_compile_definitions(xenia-lr PRIVATE XBYAK_NO_OP_NAMES XBYAK_ENABLE_OMITTED_OPERAND)
target_link_libraries(xenia-lr PRIVATE
  xenia-apu xenia-apu-nop xenia-base xenia-core xenia-cpu xenia-gpu xenia-gpu-null
  xenia-hid xenia-hid-nop xenia-kernel xenia-patcher xenia-ui xenia-vfs
  aes_128 capstone fmt dxbc imgui libavcodec libavutil mspack snappy xxhash
  xenia-gpu-vulkan xenia-ui-vulkan glslang-spirv
  xenia-cpu-backend-x64
  xenia-gpu-d3d12 xenia-ui-d3d12
)
xe_target_defaults(xenia-lr)
