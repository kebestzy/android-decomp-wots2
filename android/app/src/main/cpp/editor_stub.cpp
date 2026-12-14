// The upstream level editor (F2, Dear ImGui) is desktop-only; on Android
// these two symbols are stubs so hle.cpp / enhancements.cpp link unchanged.
// The in-game Enhancements page still changes video/lighting live; it just
// does not write mod.ini files (the corner settings menu persists instead).
#include "native/editor.h"
#include "native/editor_hooks.h"
#include <cstdio>

namespace editor {

bool event(const SDL_Event&) { return false; }

void save_graphics() {
    static bool told = false;
    if (!told) {
        told = true;
        printf("[android] editor::save_graphics ignored (use the corner settings menu)\n");
    }
}

}  // namespace editor

// Editor camera / photo mode never activate on Android.
bool Editor_Camera(float[3], float[3], float[3]) { return false; }
float Editor_Zoom() { return 0.0f; }
extern "C" int Native_PhotoHideHud() { return 0; }
extern "C" int Native_EditorPaused() { return 0; }
