cmake_minimum_required(VERSION 3.22)
project(wots2_android C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()
message(STATUS "WOTS2 Android build type: ${CMAKE_BUILD_TYPE} ABI: ${ANDROID_ABI}")

# Project root: android/app/src/main/cpp -> ../../../../.. = repo root
# (this fork keeps the decompiled sources at the root, Android app in android/)
get_filename_component(ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../../../.." ABSOLUTE)
set(WOTS2 ${ROOT})
set(THIRD ${ROOT}/third_party)

# SDL2 (official source, android-project structure): SDLActivity + EGL +
# AAudio/OpenSL audio + gamepad/touch events come from here, not reinvented.
set(SDL_SHARED ON CACHE BOOL "" FORCE)
set(SDL_STATIC OFF CACHE BOOL "" FORCE)
set(SDL_TEST OFF CACHE BOOL "" FORCE)
add_subdirectory(${THIRD}/SDL2-2.30.9 SDL2-build)

# Script VM/compiler library from upstream (no tools).
add_library(sol STATIC ${WOTS2}/lib/sol/src/vm.cpp ${WOTS2}/lib/sol/src/compiler.cpp)
target_include_directories(sol PUBLIC ${WOTS2}/lib/sol/include)
target_compile_features(sol PUBLIC cxx_std_17)

# Upstream game/engine/hal/native sources.  Only editor.cpp (Dear ImGui
# level editor, F2) is left out; editor_stub.cpp provides its two symbols.
add_library(wots2 SHARED
    android_glue.cpp
    editor_stub.cpp
    ${WOTS2}/src/main.cpp
    ${WOTS2}/src/hal/gs.cpp
    ${WOTS2}/src/hal/spu2.cpp
    ${WOTS2}/src/hal/pad.cpp
    ${WOTS2}/src/hal/iop.cpp
    ${WOTS2}/src/engine/app.cpp
    ${WOTS2}/src/engine/notice.cpp
    ${WOTS2}/src/engine/scenes.cpp
    ${WOTS2}/src/engine/scene_base.cpp
    ${WOTS2}/src/engine/font.cpp
    ${WOTS2}/src/engine/text_label.cpp
    ${WOTS2}/src/engine/window.cpp
    ${WOTS2}/src/engine/text_table.cpp
    ${WOTS2}/src/engine/containers.cpp
    ${WOTS2}/src/engine/mt_random.cpp
    ${WOTS2}/src/engine/pad_repeat.cpp
    ${WOTS2}/src/engine/param_file.cpp
    ${WOTS2}/src/engine/screen_layout.cpp
    ${WOTS2}/src/engine/sprite_draw.cpp
    ${WOTS2}/src/engine/config.cpp
    ${WOTS2}/src/engine/bgm.cpp
    ${WOTS2}/src/engine/gs_shapes.cpp
    ${WOTS2}/src/engine/model.cpp
    ${WOTS2}/src/engine/motion.cpp
    ${WOTS2}/src/game/game_scene.cpp
    ${WOTS2}/src/game/title_menu.cpp
    ${WOTS2}/src/game/title_bg.cpp
    ${WOTS2}/src/game/menu_widgets.cpp
    ${WOTS2}/src/game/settings_screen.cpp
    ${WOTS2}/src/game/chara_setup.cpp
    ${WOTS2}/src/game/name_input.cpp
    ${WOTS2}/src/game/player_data.cpp
    ${WOTS2}/src/game/item_select.cpp
    ${WOTS2}/src/game/sword_db.cpp
    ${WOTS2}/src/game/map_db.cpp
    ${WOTS2}/src/game/map_collision.cpp
    ${WOTS2}/src/game/gameplay_scene.cpp
    ${WOTS2}/src/game/world.cpp
    ${WOTS2}/src/game/hud.cpp
    ${WOTS2}/src/game/spawner.cpp
    ${WOTS2}/src/game/chara_mgr.cpp
    ${WOTS2}/src/game/chara.cpp
    ${WOTS2}/src/game/chara_body.cpp
    ${WOTS2}/src/game/chara_control.cpp
    ${WOTS2}/src/game/chara_motions.cpp
    ${WOTS2}/src/game/ai_moves.cpp
    ${WOTS2}/src/game/ai_fight.cpp
    ${WOTS2}/src/game/camera.cpp
    ${WOTS2}/src/game/pairs.cpp
    ${WOTS2}/src/game/world_objects.cpp
    ${WOTS2}/src/game/world_effects.cpp
    ${WOTS2}/src/game/status_menu.cpp
    ${WOTS2}/src/game/status_page.cpp
    ${WOTS2}/src/game/items_page.cpp
    ${WOTS2}/src/game/swords_page.cpp
    ${WOTS2}/src/game/forge.cpp
    ${WOTS2}/src/game/skill_sheets.cpp
    ${WOTS2}/src/game/sword_info.cpp
    ${WOTS2}/src/game/sword_safe.cpp
    ${WOTS2}/src/game/results_scene.cpp
    ${WOTS2}/src/game/records_screen.cpp
    ${WOTS2}/src/game/eye_catch.cpp
    ${WOTS2}/src/game/accessories.cpp
    ${WOTS2}/src/game/dropped_swords.cpp
    ${WOTS2}/src/game/shop_menu.cpp
    ${WOTS2}/src/game/text_roll.cpp
    ${WOTS2}/src/game/chara_face.cpp
    ${WOTS2}/src/game/chara_look.cpp
    ${WOTS2}/src/game/mcard.cpp
    ${WOTS2}/src/game/point_lights.cpp
    ${WOTS2}/src/game/sword_table.cpp
    ${WOTS2}/src/game/movie_scenes.cpp
    ${WOTS2}/src/game/chara_events.cpp
    ${WOTS2}/src/game/event_player.cpp
    ${WOTS2}/src/game/collision_world.cpp
    ${WOTS2}/src/game/pad_commands.cpp
    ${WOTS2}/src/game/sword_holder.cpp
    ${WOTS2}/src/game/map_routes.cpp
    ${WOTS2}/src/game/map_state.cpp
    ${WOTS2}/src/game/task.cpp
    ${WOTS2}/src/game/task_mgr.cpp
    ${WOTS2}/src/game/task_actions.cpp
    ${WOTS2}/src/game/speech.cpp
    ${WOTS2}/src/game/talk_mgr.cpp
    ${WOTS2}/src/game/day_mgr.cpp
    ${WOTS2}/src/game/pause_menu.cpp
    ${WOTS2}/src/game/area_map.cpp
    ${WOTS2}/src/game/chara_resources.cpp
    ${WOTS2}/src/native/guest.cpp
    ${WOTS2}/src/native/archive.cpp
    ${WOTS2}/src/native/launcher.cpp
    ${WOTS2}/src/native/sprites.cpp
    ${WOTS2}/src/native/texture_pack.cpp
    ${WOTS2}/src/native/model.cpp
    ${WOTS2}/src/native/hle.cpp
    ${WOTS2}/src/native/hle_gameplay.cpp
    ${WOTS2}/src/native/hle_chara.cpp
    ${WOTS2}/src/native/hle_tasks.cpp
    ${WOTS2}/src/native/hle_script.cpp
    ${WOTS2}/src/native/movie.cpp
    ${WOTS2}/src/native/mcard_native.cpp
    ${WOTS2}/src/native/mods.cpp
    ${WOTS2}/src/native/enhancements.cpp
)
# src/main.cpp's main() becomes wots2_main(); android_glue.cpp provides
# SDL_main() and hands it the extracted game-data directory as argv[1],
# which makes the upstream launcher use it directly (no desktop file
# picker, no re-exec).
set_source_files_properties(${WOTS2}/src/main.cpp PROPERTIES
    COMPILE_DEFINITIONS "main=wots2_main")

target_include_directories(wots2 PRIVATE
    ${WOTS2}/include
    ${THIRD}/xxHash-0.8.2
    # Upstream includes <SDL2/SDL.h>; SDL's own headers sit flat in include/,
    # so sdl2-shim/SDL2 is a symlink to that directory.
    ${THIRD}/sdl2-shim
)
target_compile_definitions(wots2 PRIVATE WOTS2_ANDROID=1)
# The decompiled code reads guest memory through casts of every kind
# (same flag as upstream).
target_compile_options(wots2 PRIVATE -fno-strict-aliasing -Wno-unused-parameter)
if(CMAKE_BUILD_TYPE STREQUAL "Release")
    target_compile_options(wots2 PRIVATE -O3)
endif()
target_link_options(wots2 PRIVATE -Wl,-z,max-page-size=16384)
target_link_libraries(wots2 PRIVATE
    SDL2
    sol
    GLESv3
    EGL
    log
    android
    dl
    m
)
