# Rexglue Guide
#
#   include(third_party/rexliveless/CMakeLists.txt)
#   rexglue_guide_attach(<target>)   # uses the host's existing ImGui renderer
#
# Guest exports register explicitly after the host's original exports exist.

function(rexglue_guide_attach target)
  set(dir ${CMAKE_CURRENT_FUNCTION_LIST_DIR})
  set(sources
    ${dir}/src/assets.cpp
    ${dir}/src/audio.cpp
    ${dir}/src/enumerator.cpp
    ${dir}/src/file_picker.cpp
    ${dir}/src/guest.cpp
    ${dir}/src/guide.cpp
    ${dir}/src/guide_account.cpp
    ${dir}/src/guide_config.cpp
    ${dir}/src/guide_draw.cpp
    ${dir}/src/guide_draw_list.cpp
    ${dir}/src/guide_friends.cpp
    ${dir}/src/guide_game_gamerpics.cpp
    ${dir}/src/guide_games.cpp
    ${dir}/src/guide_input.cpp
    ${dir}/src/guide_menus.cpp
    ${dir}/src/guide_menu_rows.cpp
    ${dir}/src/guide_messages.cpp
    ${dir}/src/guide_pages.cpp
    ${dir}/src/guide_popups.cpp
    ${dir}/src/guide_preferences.cpp
    ${dir}/src/guide_themes.cpp
    ${dir}/src/http.cpp
    ${dir}/src/image.cpp
    ${dir}/src/input.cpp
    ${dir}/src/key_icons.cpp
    ${dir}/src/keyboard.cpp
    ${dir}/src/live_sessions.cpp
    ${dir}/src/live_stats.cpp
    ${dir}/src/live_storage.cpp
    ${dir}/src/mock_backend.cpp
    ${dir}/src/net.cpp
    ${dir}/src/photo.cpp
    ${dir}/src/server_backend.cpp
    ${dir}/src/theme_background.cpp
    ${dir}/src/themes.cpp
    ${dir}/src/ui.cpp
    ${dir}/src/xam_keyboard.cpp
    ${dir}/src/xam_live.cpp
  )
  target_sources(${target} PRIVATE ${sources})
  # src/assets.cpp includes "<asset>.inc" for each file in assets/: the bytes as
  # a comma-separated list, generated here since #embed needs clang 19.
  set(inc_dir ${CMAKE_BINARY_DIR}/rexglue_guide_assets)
  set(chime "${dir}/assets/sounds/achievement.wav")
  if(NOT EXISTS "${chime}")
    message(FATAL_ERROR "Missing Guide achievement chime: ${chime}")
  endif()
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${chime}")
  file(GLOB_RECURSE asset_files CONFIGURE_DEPENDS ${dir}/assets/*)
  foreach(asset ${asset_files})
    file(RELATIVE_PATH rel ${dir}/assets ${asset})
    set(inc ${inc_dir}/${rel}.inc)
    if(asset STREQUAL chime OR NOT EXISTS ${inc} OR ${asset} IS_NEWER_THAN ${inc})
      file(READ ${asset} hex HEX)
      string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," hex "${hex}")
      file(CONFIGURE OUTPUT "${inc}" CONTENT "${hex}\n")
    endif()
  endforeach()
  target_include_directories(${target} PRIVATE ${inc_dir})
  # The Guide reads its settings with getenv, which MSVC's CRT marks deprecated
  # in favour of _dupenv_s (Windows only).
  if(WIN32)
    set_source_files_properties(${sources} PROPERTIES COMPILE_DEFINITIONS _CRT_SECURE_NO_WARNINGS)
  else()
    # HTTPS loads the system's libcurl with dlopen (src/http.cpp).
    target_link_libraries(${target} PRIVATE ${CMAKE_DL_LIBS})
  endif()
  target_include_directories(${target} PRIVATE ${dir}/include ${dir}/third_party)
  target_compile_definitions(${target} PRIVATE ImTextureID_Invalid=0)
  target_link_libraries(${target} PRIVATE SDL3::SDL3-static)
  # The photo picker's Open dialog (file_picker.cpp).
  if(WIN32)
    target_link_libraries(${target} PRIVATE comdlg32 ole32 winhttp ws2_32)
  endif()
endfunction()
