function(acfa_android_graphics target)
  set(gpu "${CMAKE_CURRENT_FUNCTION_LIST_DIR}")
  target_sources(${target} PRIVATE
    ${gpu}/../rsx/rsx_core.cpp
    ${gpu}/../rsx/rsx_methods.cpp
    ${gpu}/android_surface.cpp
    ${gpu}/program_warmup.cpp
    ${gpu}/gles_renderer.cpp
    ${gpu}/rsx_texture.cpp
    ${gpu}/vp_glsl.cpp
    ${gpu}/fp_glsl.cpp)
  target_link_libraries(${target} PRIVATE EGL GLESv3 android log)
endfunction()
