// (c) JasperEngine contributors
// SPDX-License-Identifier: MIT
//
// Native Android editor backend: EGL/GLES3 window, ImGui's Android input backend,
// the shared EditorFrame loop and the Java NativeActivity IME bridge.

#include "Backend.h"
#include "EditorFrame.h"
#include "EditorHost.h"
#include "Platform.h"
#include "App.h"
#include "AppSettings.h"
#include "Theme.h"
#include "window/SceneWindow.h"
#include "window/StatusBar.h"
#include "Out.h"
#include "renderer/Renderer.h"
#include "mcp/McpServer.h"
#include "mcp/McpAndroid.h"
#include "mcp/McpCall.h"
#include "diag/HangWatchdog.h"
#include "json.hpp"

#include "imgui.h"
#include "external/IconsFontAwesome6.h"
#include "imgui_internal.h"
#include "imgui_impl_android.h"

#include <android/input.h>
#include <android/keycodes.h>
#include <android/log.h>
#include <android/looper.h>
#include <android/native_window.h>
#include <android_native_app_glue.h>
#include <jni.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

using namespace jasperengine;
using namespace jasperengine::editor;

namespace jasperengine::editor{
    void runAndroidEditor(struct android_app* app);
}

namespace {

constexpr const char* LOG_TAG = "JasperEditor";
constexpr double FRAME_PERIOD = 1.0 / 60.0;

struct AndroidState{
    struct android_app* app = nullptr;
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLSurface surface = EGL_NO_SURFACE;
    EGLContext context = EGL_NO_CONTEXT;
    ANativeWindow* window = nullptr;

    std::unique_ptr<Renderer> renderer;
    EditorFrame editorFrame;
    bool editorCreated = false;
    bool windowReady = false;
    bool shouldClose = false;
    bool focused = true;
    bool backgrounded = false;
    bool watchdogPaused = false;
    bool androidImGuiInitialized = false;
    int width = 1;
    int height = 1;
    JNIEnv* jniEnv = nullptr;
    bool jniAttached = false;
    std::mutex displayMutex;
    float uiDensity = 1.0f;
    int insetLeft = 0;
    int insetTop = 0;
    int insetRight = 0;
    int insetBottom = 0;
};

struct PendingInput{
    std::mutex mutex;
    std::string text;
    std::vector<std::pair<int, bool>> keys;
    int backspaces = 0;
};

PendingInput pendingInput;

AndroidState state;

struct TouchPoint{
    int32_t id = -1;
    enum class Mode{ MoveStick, FlyStick, ScenePending, SceneCamera, SceneGizmo } mode = Mode::ScenePending;
    float startX = 0.0f;
    float startY = 0.0f;
    float x = 0.0f;
    float y = 0.0f;
    bool dragStarted = false;
    int hoverFrame = 0;
};

struct TouchState{
    TouchPoint points[8];
    int pointCount = 0;
    bool moveForward = false;
    bool moveBack = false;
    bool moveLeft = false;
    bool moveRight = false;
    bool flyForward = false;
    bool flyBack = false;
    bool flyUp = false;
    bool flyDown = false;
    bool keyW = false;
    bool keyS = false;
    bool keyA = false;
    bool keyD = false;
    bool keyE = false;
    bool keyQ = false;
    int frameSerial = 0;
    bool pendingClick = false;
    bool pendingRelease = false;
    float clickX = 0.0f;
    float clickY = 0.0f;
    bool consoleOpen = false;
    bool keyboardShown = false;
    bool backspaceDown = false;
    int pendingBackspaces = 0;
    char consoleInput[1024] = {};
    std::string consoleOutput = "call <tool> <json>  |  list";
};

void tryStartSceneDrag(TouchPoint& p);
void advancePendingSceneDrags();

TouchState touch;

struct TouchScrollState{
    bool candidate = false;
    bool scrolling = false;
    bool scrollbarDrag = false;
    bool horizontal = false;
    int32_t pointerId = -1;
    float startX = 0.0f;
    float startY = 0.0f;
    float x = 0.0f;
    float y = 0.0f;
    float startScrollX = 0.0f;
    float startScrollY = 0.0f;
    ImGuiWindow* window = nullptr;
    int startFrame = 0;
};

TouchScrollState uiScroll;

TouchPoint* findTouch(int32_t id){
    for (int i = 0; i < touch.pointCount; i++)
        if (touch.points[i].id == id) return &touch.points[i];
    return nullptr;
}

TouchPoint* addTouch(int32_t id, float x, float y, TouchPoint::Mode mode){
    if (touch.pointCount >= 8) return nullptr;
    TouchPoint& p = touch.points[touch.pointCount++];
    p = TouchPoint{};
    p.id = id;
    p.mode = mode;
    p.startX = p.x = x;
    p.startY = p.y = y;
    return &p;
}

void removeTouch(int32_t id){
    for (int i = 0; i < touch.pointCount; i++){
        if (touch.points[i].id == id){
            touch.points[i] = touch.points[--touch.pointCount];
            return;
        }
    }
}

struct AndroidDisplaySnapshot{
    float density = 1.0f;
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;
};

AndroidDisplaySnapshot readDisplaySnapshot(){
    std::lock_guard<std::mutex> lock(state.displayMutex);
    return {std::clamp(state.uiDensity, 1.0f, 2.0f), state.insetLeft, state.insetTop, state.insetRight, state.insetBottom};
}

float androidControlScale(){
    const AndroidDisplaySnapshot display = readDisplaySnapshot();
    return display.density * std::clamp(AppSettings::getUiScale(), 0.5f, 3.0f);
}

float androidWindowDpiScale(ImGuiViewport*){
    return readDisplaySnapshot().density;
}

ImVec4 androidWorkAreaInsets(ImGuiViewport*){
    if (AppSettings::getUseNotchArea()) return ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    const AndroidDisplaySnapshot display = readDisplaySnapshot();
    return ImVec4(static_cast<float>(display.left), static_cast<float>(display.top),
                  static_cast<float>(display.right), static_cast<float>(display.bottom));
}

struct MobileSceneLayout{
    bool active = false;
    uint32_t sceneId = 0;
    float viewX = 0.0f;
    float viewY = 0.0f;
    float viewWidth = 0.0f;
    float viewHeight = 0.0f;
    float lookTop = 0.0f;
    float joyX = 0.0f;
    float joyY = 0.0f;
    float flyX = 0.0f;
    float flyY = 0.0f;
    float joyRadius = 0.0f;
};

MobileSceneLayout getMobileSceneLayout(){
    MobileSceneLayout layout;
    if (!state.editorCreated || state.shouldClose) return layout;
    App& app = Backend::getApp();
    if (app.isProjectHubOpen() || app.isProjectLoading()) return layout;
    if (GImGui) {
        if (ImGui::GetTopMostPopupModal() != nullptr) return layout;
        // Menus, combos and context menus are popups too: the touch overlay must not draw over them
        // or take their touches while they are open.
        if (ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel)) return layout;
    }
    if (touch.consoleOpen) return layout;
    if (ImGui::GetCurrentContext() && ImGui::GetIO().WantTextInput) return layout;
    Project* project = app.getProject();
    if (!project || project->isAnyScenePlaying()) return layout;
    SceneProject* scene = project->getSelectedScene();
    if (!scene || !scene->scene || !scene->isVisible || scene->sceneType != SceneType::SCENE_3D) return layout;
    SceneWindow* sceneWindow = app.getSceneWindow();
    if (!sceneWindow) return layout;
    float x = 0.0f, y = 0.0f, width = 0.0f, height = 0.0f;
    if (!sceneWindow->getViewRect(scene->id, x, y, width, height)) return layout;
    if (width < 160.0f || height < 120.0f) return layout;
    const ImVec2 origin = ImGui::GetMainViewport() ? ImGui::GetMainViewport()->Pos : ImVec2(0.0f, 0.0f);
    x += origin.x;
    y += origin.y;
    const float scale = androidControlScale();
    const float margin = 14.0f * scale;
    const float radius = std::max(40.0f * scale, std::min(width, height) * 0.10f);
    layout.active = true;
    layout.sceneId = scene->id;
    layout.viewX = x;
    layout.viewY = y;
    layout.viewWidth = width;
    layout.viewHeight = height;
    layout.lookTop = y + std::min(56.0f * scale, height * 0.30f);
    layout.joyX = x + margin + radius;
    layout.joyY = y + height - margin - radius;
    layout.flyX = x + width - margin - radius;
    layout.flyY = y + height - margin - radius;
    layout.joyRadius = radius;
    return layout;
}

bool isScenePointExposed(const MobileSceneLayout& layout, float x, float y){
    if (!layout.active || layout.sceneId == 0) return false;
    SceneWindow* sceneWindow = Backend::getApp().getSceneWindow();
    return sceneWindow && sceneWindow->isViewPointExposed(layout.sceneId, x, y);
}

bool isStickExposed(const MobileSceneLayout& layout, float baseX, float baseY, float radius){
    if (!isScenePointExposed(layout, baseX, baseY)) return false;
    constexpr int samples = 8;
    constexpr float twoPi = 6.28318530717958647692f;
    for (int i = 0; i < samples; i++){
        const float angle = twoPi * static_cast<float>(i) / static_cast<float>(samples);
        if (!isScenePointExposed(layout, baseX + std::cos(angle) * radius, baseY + std::sin(angle) * radius)) return false;
    }
    return true;
}

bool inStick(float x, float y, float baseX, float baseY, float radius){
    const float dx = x - baseX;
    const float dy = y - baseY;
    const float reach = radius * 1.25f;
    return dx * dx + dy * dy <= reach * reach;
}

bool inMoveJoystick(const MobileSceneLayout& layout, float x, float y){
    return layout.active && isStickExposed(layout, layout.joyX, layout.joyY, layout.joyRadius) &&
           inStick(x, y, layout.joyX, layout.joyY, layout.joyRadius);
}

bool inFlyJoystick(const MobileSceneLayout& layout, float x, float y){
    return layout.active && isStickExposed(layout, layout.flyX, layout.flyY, layout.joyRadius) &&
           inStick(x, y, layout.flyX, layout.flyY, layout.joyRadius);
}

bool inCameraZone(const MobileSceneLayout& layout, float x, float y){
    if (!layout.active || !isScenePointExposed(layout, x, y)) return false;
    return x >= layout.viewX && x <= layout.viewX + layout.viewWidth &&
           y >= layout.lookTop && y <= layout.viewY + layout.viewHeight &&
           !inMoveJoystick(layout, x, y) && !inFlyJoystick(layout, x, y);
}

void applyJoystickKeys(){
    ImGuiIO& io = ImGui::GetIO();
    auto apply = [&](ImGuiKey key, bool down, bool& state){
        if (down != state){
            io.AddKeyEvent(key, down);
            state = down;
        }
    };
    apply(ImGuiKey_W, touch.moveForward || touch.flyForward, touch.keyW);
    apply(ImGuiKey_S, touch.moveBack || touch.flyBack, touch.keyS);
    apply(ImGuiKey_A, touch.moveLeft, touch.keyA);
    apply(ImGuiKey_D, touch.moveRight, touch.keyD);
    apply(ImGuiKey_E, touch.flyUp, touch.keyE);
    apply(ImGuiKey_Q, touch.flyDown, touch.keyQ);
}

void clearMoveJoystick(){
    touch.moveForward = touch.moveBack = touch.moveLeft = touch.moveRight = false;
    applyJoystickKeys();
}

void clearFlyJoystick(){
    touch.flyForward = touch.flyBack = touch.flyUp = touch.flyDown = false;
    applyJoystickKeys();
}

void clearJoystickKeys(){
    touch.moveForward = touch.moveBack = touch.moveLeft = touch.moveRight = false;
    touch.flyForward = touch.flyBack = touch.flyUp = touch.flyDown = false;
    applyJoystickKeys();
}

void cancelJoystickTouches(){
    bool hadTouch = false;
    for (int i = touch.pointCount - 1; i >= 0; i--){
        const TouchPoint::Mode mode = touch.points[i].mode;
        if (mode == TouchPoint::Mode::MoveStick || mode == TouchPoint::Mode::FlyStick){
            removeTouch(touch.points[i].id);
            hadTouch = true;
        }
    }
    if (hadTouch || touch.moveForward || touch.moveBack || touch.moveLeft || touch.moveRight ||
        touch.flyForward || touch.flyBack || touch.flyUp || touch.flyDown){
        clearJoystickKeys();
    }
}

void cancelCoveredJoystickTouches(const MobileSceneLayout& layout){
    for (int i = touch.pointCount - 1; i >= 0; i--){
        const TouchPoint::Mode mode = touch.points[i].mode;
        if (mode == TouchPoint::Mode::MoveStick &&
            (!layout.active || !isStickExposed(layout, layout.joyX, layout.joyY, layout.joyRadius))){
            removeTouch(touch.points[i].id);
            clearMoveJoystick();
        }else if (mode == TouchPoint::Mode::FlyStick &&
                 (!layout.active || !isStickExposed(layout, layout.flyX, layout.flyY, layout.joyRadius))){
            removeTouch(touch.points[i].id);
            clearFlyJoystick();
        }
    }
}

void updateMoveJoystick(const TouchPoint& p, float radius){
    const float dx = p.x - p.startX;
    const float dy = p.startY - p.y;
    const float deadZone = radius * 0.25f;
    touch.moveForward = dy > deadZone;
    touch.moveBack = dy < -deadZone;
    touch.moveLeft = dx < -deadZone;
    touch.moveRight = dx > deadZone;
    applyJoystickKeys();
}

// Right stick: horizontal drives forward/back, vertical drives altitude (E/Q).
void updateFlyJoystick(const TouchPoint& p, float radius){
    const float dx = p.x - p.startX;
    const float dy = p.startY - p.y;
    const float deadZone = radius * 0.25f;
    touch.flyForward = dx > deadZone;
    touch.flyBack = dx < -deadZone;
    touch.flyUp = dy > deadZone;
    touch.flyDown = dy < -deadZone;
    applyJoystickKeys();
}

ImGuiWindow* hoveredWindowAt(float x, float y){
    if (!GImGui) return nullptr;
    ImGuiWindow* hovered = nullptr;
    ImGuiWindow* underMoving = nullptr;
    ImGui::FindHoveredWindowEx(ImVec2(x, y), false, &hovered, &underMoving);
    return hovered;
}

bool inWindowTitleBar(float x, float y){
    ImGuiWindow* hovered = hoveredWindowAt(x, y);
    const ImVec2 point(x, y);
    for (ImGuiWindow* window = hovered; window; window = window->ParentWindow){
        if (!(window->Flags & ImGuiWindowFlags_NoTitleBar) && window->TitleBarHeight > 0.0f &&
            window->TitleBarRect().Contains(point)) return true;
    }
    return false;
}

// ImGui is already moving a window, dragging an item, or in a drag/drop: a swipe must not take it over.
bool imguiOwnsDrag(){
    ImGuiContext* ctx = ImGui::GetCurrentContext();
    if (!ctx) return false;
    if (ctx->MovingWindow || ctx->DragDropActive) return true;
    if (ctx->ActiveId != 0){
        const bool windowMoveId = ctx->ActiveIdWindow && ctx->ActiveId == ctx->ActiveIdWindow->MoveId;
        if (!windowMoveId) return true;
    }
    return false;
}

bool onScrollbarAt(float x, float y){
    ImGuiWindow* window = hoveredWindowAt(x, y);
    const float padding = std::max(6.0f * androidControlScale(), 4.0f);
    for (; window; window = window->ParentWindow){
        if (window->ScrollbarY && window->ScrollMax.y > 0.0f){
            ImRect rect = ImGui::GetWindowScrollbarRect(window, ImGuiAxis_Y);
            rect.Expand(ImVec2(padding, padding));
            if (rect.Contains(ImVec2(x, y))) return true;
        }
        if (window->ScrollbarX && window->ScrollMax.x > 0.0f){
            ImRect rect = ImGui::GetWindowScrollbarRect(window, ImGuiAxis_X);
            rect.Expand(ImVec2(padding, padding));
            if (rect.Contains(ImVec2(x, y))) return true;
        }
    }
    return false;
}

struct ScrollTarget{
    ImGuiWindow* window = nullptr;
    bool horizontal = false;
};

ScrollTarget findScrollTarget(float startX, float startY, float dx, float dy){
    ScrollTarget target;
    ImGuiWindow* window = hoveredWindowAt(startX, startY);
    if (!window && GImGui) window = GImGui->HoveredWindow;
    const bool wantHorizontal = std::fabs(dx) > std::fabs(dy);
    for (; window; window = window->ParentWindow){
        if (window->Flags & ImGuiWindowFlags_NoScrollWithMouse) continue;
        const bool canY = window->ScrollMax.y > 0.0f;
        const bool canX = window->ScrollMax.x > 0.0f;
        if (!canX && !canY) continue;
        if (wantHorizontal){
            if (canX){ target.window = window; target.horizontal = true; return target; }
            target.window = window; target.horizontal = false; return target;
        }
        if (canY){ target.window = window; target.horizontal = false; return target; }
        target.window = window; target.horizontal = true; return target;
    }
    return target;
}

void resetTouchScroll(){
    uiScroll = TouchScrollState{};
}

void androidAfterNewFrame(){
    touch.frameSerial++;
    advancePendingSceneDrags();
    if (!uiScroll.candidate && !uiScroll.scrolling) return;
    ImGuiIO& io = ImGui::GetIO();
    if (uiScroll.candidate && !uiScroll.scrolling){
        // Give ImGui one full UI frame to claim the press (window move, slider, button, tab)
        // before a swipe turns it into a scroll.
        if (touch.frameSerial < uiScroll.startFrame + 2) return;
        const float dx = uiScroll.x - uiScroll.startX;
        const float dy = uiScroll.y - uiScroll.startY;
        const float slop = std::max(8.0f, 6.0f * androidControlScale());
        if (dx * dx + dy * dy < slop * slop) return;
        if (imguiOwnsDrag()){
            resetTouchScroll();
            return;
        }
        const ScrollTarget target = findScrollTarget(uiScroll.startX, uiScroll.startY, dx, dy);
        if (!target.window){
            resetTouchScroll();
            return;
        }
        uiScroll.candidate = false;
        uiScroll.scrolling = true;
        uiScroll.window = target.window;
        uiScroll.horizontal = target.horizontal;
        uiScroll.startScrollX = target.window->Scroll.x;
        uiScroll.startScrollY = target.window->Scroll.y;
        ImGui::ClearActiveID();
        io.AddMouseButtonEvent(0, false);
    }
    if (uiScroll.scrolling && uiScroll.window){
        // Swipe scrolling consumes MOVE events before ImGui sees them, so keep the frame loop awake.
        Backend::getApp().requestFrame();
        ImGuiWindow* window = uiScroll.window;
        const float dx = uiScroll.x - uiScroll.startX;
        const float dy = uiScroll.y - uiScroll.startY;
        if (uiScroll.horizontal && window->ScrollMax.x > 0.0f){
            ImGui::SetScrollX(window, std::clamp(uiScroll.startScrollX - dx, 0.0f, window->ScrollMax.x));
        }else if (!uiScroll.horizontal && window->ScrollMax.y > 0.0f){
            ImGui::SetScrollY(window, std::clamp(uiScroll.startScrollY - dy, 0.0f, window->ScrollMax.y));
        }
    }
}

void beginCameraDrag(TouchPoint& p){
    ImGuiIO& io = ImGui::GetIO();
    io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
    io.AddMousePosEvent(p.startX, p.startY);
    io.AddMouseButtonEvent(1, true);
    p.dragStarted = true;
}

void endCameraDrag(TouchPoint& p){
    if (!p.dragStarted) return;
    ImGuiIO& io = ImGui::GetIO();
    io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
    io.AddMousePosEvent(p.x, p.y);
    io.AddMouseButtonEvent(1, false);
    p.dragStarted = false;
}

void beginGizmoDrag(TouchPoint& p){
    ImGuiIO& io = ImGui::GetIO();
    io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
    io.AddMousePosEvent(p.startX, p.startY);
    io.AddMouseButtonEvent(0, true);
    p.dragStarted = true;
}

void endGizmoDrag(TouchPoint& p){
    if (!p.dragStarted) return;
    ImGuiIO& io = ImGui::GetIO();
    io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
    io.AddMousePosEvent(p.x, p.y);
    io.AddMouseButtonEvent(0, false);
    p.dragStarted = false;
}

void queueClick(const TouchPoint& p){
    touch.pendingClick = true;
    touch.clickX = p.startX;
    touch.clickY = p.startY;
}

bool sceneTouchOnGizmo(){
    App& app = Backend::getApp();
    Project* project = app.getProject();
    SceneProject* scene = project ? project->getSelectedScene() : nullptr;
    SceneWindow* sceneWindow = app.getSceneWindow();
    return scene && sceneWindow && sceneWindow->isGizmoAtTouch(scene->id);
}

void tryStartSceneDrag(TouchPoint& p){
    if (p.mode != TouchPoint::Mode::ScenePending || p.dragStarted) return;
    const float dx = p.x - p.startX;
    const float dy = p.y - p.startY;
    const float slop = 10.0f * androidControlScale();
    if (dx * dx + dy * dy <= slop * slop) return;
    if (sceneTouchOnGizmo()){
        p.mode = TouchPoint::Mode::SceneGizmo;
        beginGizmoDrag(p);
    }else{
        p.mode = TouchPoint::Mode::SceneCamera;
        beginCameraDrag(p);
    }
}

// A fast flick can cross the slop before the hover frame has drawn; retry once it has.
void advancePendingSceneDrags(){
    for (int i = 0; i < touch.pointCount; i++){
        TouchPoint& p = touch.points[i];
        if (p.mode != TouchPoint::Mode::ScenePending || p.dragStarted) continue;
        if (touch.frameSerial >= p.hoverFrame + 2) tryStartSceneDrag(p);
    }
}

void cancelAllTouches(){
    for (int i = 0; i < touch.pointCount; i++){
        if (touch.points[i].mode == TouchPoint::Mode::SceneCamera) endCameraDrag(touch.points[i]);
        else if (touch.points[i].mode == TouchPoint::Mode::SceneGizmo) endGizmoDrag(touch.points[i]);
    }
    touch.pointCount = 0;
    clearJoystickKeys();
    resetTouchScroll();
}

void runConsoleCommand(){
    std::string line(touch.consoleInput);
    while (!line.empty() && std::isspace(static_cast<unsigned char>(line.front()))) line.erase(line.begin());
    while (!line.empty() && std::isspace(static_cast<unsigned char>(line.back()))) line.pop_back();
    if (line.empty()) return;
    touch.consoleInput[0] = '\0';

    if (line == "list"){
        std::string names;
        for (const auto& def : mcp::McpServer::get().registry().tools()){
            if (!names.empty()) names += ", ";
            names += def.name;
        }
        touch.consoleOutput = names.empty() ? "No tools" : names;
        return;
    }
    if (line.rfind("call ", 0) == 0) line.erase(0, 5);
    const size_t space = line.find(' ');
    const std::string tool = space == std::string::npos ? line : line.substr(0, space);
    std::string argsText = space == std::string::npos ? "{}" : line.substr(space + 1);
    if (argsText.empty()) argsText = "{}";
    nlohmann::json args;
    try{
        args = nlohmann::json::parse(argsText);
    }catch (const std::exception& e){
        touch.consoleOutput = std::string("Invalid JSON: ") + e.what();
        return;
    }
    touch.consoleOutput = "Running " + tool + "...";
    mcp::McpServer::get().runLocal(tool, args, "android-console", [](const mcp::ToolResult& result){
        touch.consoleOutput = result.text.empty() ? (result.isError ? "Failed" : "Done") : result.text;
    });
}

void drawAndroidCliSegment(){
    App& app = Backend::getApp();
    if (app.isProjectHubOpen() || app.isProjectLoading()) return;
    const char* label = touch.consoleOpen ? ICON_FA_TERMINAL " CLI v" : ICON_FA_TERMINAL " CLI >";
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(ImGui::GetStyle().FramePadding.x, 0.0f));
    if (ImGui::SmallButton(label)) touch.consoleOpen = !touch.consoleOpen;
    ImGui::PopStyleVar();
    ImGui::SameLine();
}

void logInfo(const char* format, ...){
    char buffer[1024];
    va_list args;
    va_start(args, format);
    std::vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    __android_log_print(ANDROID_LOG_INFO, LOG_TAG, "%s", buffer);
}

void logError(const char* format, ...){
    char buffer[1024];
    va_list args;
    va_start(args, format);
    std::vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, "%s", buffer);
}

std::string internalLogFilePath;
std::string externalLogDirectory;
std::mutex logPathMutex;

void copyLogFileIfNeeded(const std::filesystem::path& source, const std::filesystem::path& destination){
    if (source.empty() || destination.empty() || source == destination) return;
    std::error_code ec;
    if (!std::filesystem::exists(source, ec) || std::filesystem::exists(destination, ec)) return;
    std::filesystem::create_directories(destination.parent_path(), ec);
    ec.clear();
    std::filesystem::copy_file(source, destination, std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) logError("Could not copy log to %s: %s", destination.string().c_str(), ec.message().c_str());
}

void configureExternalLogDirectory(const std::string& directory){
    std::lock_guard<std::mutex> lock(logPathMutex);
    if (directory.empty() || directory == externalLogDirectory) return;
    std::error_code ec;
    const std::filesystem::path logDirectory(directory);
    std::filesystem::create_directories(logDirectory, ec);
    if (ec){
        logError("Could not create external log directory %s: %s", directory.c_str(), ec.message().c_str());
        return;
    }
    const std::filesystem::path logFile = logDirectory / "editor.log";
    if (!internalLogFilePath.empty()){
        copyLogFileIfNeeded(internalLogFilePath, logFile);
        const std::filesystem::path internalReports = std::filesystem::path(internalLogFilePath).parent_path() / "reports";
        const std::filesystem::path externalReports = logDirectory / "reports";
        if (std::filesystem::exists(internalReports, ec) && !std::filesystem::exists(externalReports, ec)){
            std::error_code copyError;
            std::filesystem::copy(internalReports, externalReports,
                                  std::filesystem::copy_options::recursive | std::filesystem::copy_options::skip_existing,
                                  copyError);
            if (copyError) logError("Could not copy crash reports to %s: %s", externalReports.string().c_str(), copyError.message().c_str());
        }
    }
    externalLogDirectory = directory;
    setenv("JASPERENGINE_LOG_DIR", externalLogDirectory.c_str(), 1);
    setenv("JASPERENGINE_DIAGNOSTICS_DIR", externalLogDirectory.c_str(), 1);
    Out::setLogFile(logFile);
    logInfo("External log file: %s", logFile.string().c_str());
}

std::string queryExternalLogDirectoryFromJava(){
    if (!state.jniEnv || !state.app || !state.app->activity || !state.app->activity->clazz) return {};
    JNIEnv* env = state.jniEnv;
    jobject activity = state.app->activity->clazz;
    jclass cls = env->GetObjectClass(activity);
    if (!cls) return {};
    std::string result;
    jmethodID hasAccess = env->GetMethodID(cls, "hasAllFilesAccess", "()Z");
    if (hasAccess && env->CallBooleanMethod(activity, hasAccess)){
        jmethodID getDirectory = env->GetMethodID(cls, "getExternalLogDirectory", "()Ljava/lang/String;");
        if (getDirectory){
            auto value = static_cast<jstring>(env->CallObjectMethod(activity, getDirectory));
            if (value){
                const char* utf8 = env->GetStringUTFChars(value, nullptr);
                if (utf8){
                    result = utf8;
                    env->ReleaseStringUTFChars(value, utf8);
                }
                env->DeleteLocalRef(value);
            }
        }
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(cls);
    return result;
}

std::string queryDocumentsDirectoryFromJava(){
    if (!state.jniEnv || !state.app || !state.app->activity || !state.app->activity->clazz) return {};
    JNIEnv* env = state.jniEnv;
    jobject activity = state.app->activity->clazz;
    jclass cls = env->GetObjectClass(activity);
    if (!cls) return {};
    std::string result;
    jmethodID getDirectory = env->GetMethodID(cls, "getDocumentsDirectory", "()Ljava/lang/String;");
    if (getDirectory){
        auto value = static_cast<jstring>(env->CallObjectMethod(activity, getDirectory));
        if (value){
            const char* utf8 = env->GetStringUTFChars(value, nullptr);
            if (utf8){
                result = utf8;
                env->ReleaseStringUTFChars(value, utf8);
            }
            env->DeleteLocalRef(value);
        }
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(cls);
    return result;
}

std::string queryClipboardTextFromJava(){
    if (!state.jniEnv || !state.app || !state.app->activity || !state.app->activity->clazz) return {};
    JNIEnv* env = state.jniEnv;
    if (env->ExceptionCheck()) env->ExceptionClear();
    jobject activity = state.app->activity->clazz;
    jclass cls = env->GetObjectClass(activity);
    if (!cls) return {};
    std::string result;
    jmethodID getText = env->GetMethodID(cls, "getClipboardText", "()Ljava/lang/String;");
    if (getText){
        auto value = static_cast<jstring>(env->CallObjectMethod(activity, getText));
        if (env->ExceptionCheck()){
            env->ExceptionClear();
        } else if (value){
            const char* utf8 = env->GetStringUTFChars(value, nullptr);
            if (utf8){
                result = utf8;
                env->ReleaseStringUTFChars(value, utf8);
            }
            env->DeleteLocalRef(value);
        }
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(cls);
    return result;
}

void setClipboardTextFromJava(const std::string& text){
    if (!state.jniEnv || !state.app || !state.app->activity || !state.app->activity->clazz) return;
    JNIEnv* env = state.jniEnv;
    if (env->ExceptionCheck()) env->ExceptionClear();
    jobject activity = state.app->activity->clazz;
    jclass cls = env->GetObjectClass(activity);
    if (!cls) return;
    jmethodID setText = env->GetMethodID(cls, "setClipboardText", "(Ljava/lang/String;)V");
    if (setText){
        jstring value = env->NewStringUTF(text.c_str());
        if (value){
            env->CallVoidMethod(activity, setText, value);
            env->DeleteLocalRef(value);
        }
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(cls);
}

const char* androidImGuiGetClipboardText(ImGuiContext*){
    static std::string clipboard;
    clipboard = queryClipboardTextFromJava();
    return clipboard.empty() ? nullptr : clipboard.c_str();
}

void androidImGuiSetClipboardText(ImGuiContext*, const char* text){
    setClipboardTextFromJava(text ? text : "");
}

void installAndroidClipboardCallbacks(){
    if (!ImGui::GetCurrentContext()) return;
    ImGuiPlatformIO& platformIo = ImGui::GetPlatformIO();
    platformIo.Platform_GetClipboardTextFn = androidImGuiGetClipboardText;
    platformIo.Platform_SetClipboardTextFn = androidImGuiSetClipboardText;
}

void appendJavaStartupLog(const char* message){
    if (!message || !state.jniEnv || !state.app || !state.app->activity || !state.app->activity->clazz) return;
    JNIEnv* env = state.jniEnv;
    if (env->ExceptionCheck()) env->ExceptionClear();
    jclass cls = env->GetObjectClass(state.app->activity->clazz);
    if (!cls) return;
    jmethodID method = env->GetStaticMethodID(cls, "logStartup", "(Ljava/lang/String;)V");
    if (method){
        jstring text = env->NewStringUTF(message);
        if (text){
            env->CallStaticVoidMethod(cls, method, text);
            env->DeleteLocalRef(text);
        }
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(cls);
}

bool createEglSurface(struct android_app* app){
    if (!app || !app->window) {
        logError("createEglSurface: no native window");
        return false;
    }

    state.app = app;
    state.window = app->window;
    ANativeWindow_acquire(state.window);

    state.display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (state.display == EGL_NO_DISPLAY){
        logError("eglGetDisplay failed (error=0x%x)", static_cast<unsigned int>(eglGetError()));
        return false;
    }
    if (!eglInitialize(state.display, nullptr, nullptr)){
        logError("eglInitialize failed (error=0x%x)", static_cast<unsigned int>(eglGetError()));
        return false;
    }

    const EGLint configAttribs[] = {
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8, EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8,
        EGL_NONE
    };
    const EGLint fallbackConfigAttribs[] = {
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
        EGL_DEPTH_SIZE, 16, EGL_NONE
    };
    EGLConfig config = nullptr;
    EGLint numConfigs = 0;
    auto chooseConfig = [&](const EGLint* attribs) {
        config = nullptr;
        numConfigs = 0;
        return eglChooseConfig(state.display, attribs, &config, 1, &numConfigs) && numConfigs > 0 && config != nullptr;
    };
    if (!chooseConfig(configAttribs)){
        logError("eglChooseConfig failed (error=0x%x); retrying with fallback attributes", static_cast<unsigned int>(eglGetError()));
        if (!chooseConfig(fallbackConfigAttribs)){
            logError("eglChooseConfig fallback failed (error=0x%x)", static_cast<unsigned int>(eglGetError()));
            return false;
        }
    }
    logInfo("EGL config selected: numConfigs=%d", numConfigs);

    EGLint nativeVisual = 0;
    if (!eglGetConfigAttrib(state.display, config, EGL_NATIVE_VISUAL_ID, &nativeVisual)){
        logError("eglGetConfigAttrib(native visual) failed (error=0x%x)", static_cast<unsigned int>(eglGetError()));
    }
    const int geometryResult = ANativeWindow_setBuffersGeometry(state.window, 0, 0, nativeVisual);
    if (geometryResult != 0){
        logError("ANativeWindow_setBuffersGeometry failed: %d", geometryResult);
    }

    const EGLint contextAttribs[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    state.context = eglCreateContext(state.display, config, EGL_NO_CONTEXT, contextAttribs);
    if (state.context == EGL_NO_CONTEXT){
        logError("eglCreateContext failed (error=0x%x)", static_cast<unsigned int>(eglGetError()));
        return false;
    }
    state.surface = eglCreateWindowSurface(state.display, config, state.window, nullptr);
    if (state.surface == EGL_NO_SURFACE){
        logError("eglCreateWindowSurface failed (error=0x%x)", static_cast<unsigned int>(eglGetError()));
        return false;
    }
    if (!eglMakeCurrent(state.display, state.surface, state.surface, state.context)){
        logError("eglMakeCurrent failed (error=0x%x)", static_cast<unsigned int>(eglGetError()));
        return false;
    }
    eglSwapInterval(state.display, 1);
    state.width = ANativeWindow_getWidth(state.window);
    state.height = ANativeWindow_getHeight(state.window);
    state.windowReady = true;
    const char* glVersion = reinterpret_cast<const char*>(glGetString(GL_VERSION));
    const char* glRenderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
    logInfo("EGL ready: %dx%d GL_VERSION=%s GL_RENDERER=%s",
            state.width, state.height, glVersion ? glVersion : "(null)", glRenderer ? glRenderer : "(null)");
    return true;
}

void destroyEglSurface(){
    if (state.display != EGL_NO_DISPLAY){
        eglMakeCurrent(state.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (state.surface != EGL_NO_SURFACE) eglDestroySurface(state.display, state.surface);
        if (state.context != EGL_NO_CONTEXT) eglDestroyContext(state.display, state.context);
        eglTerminate(state.display);
    }
    state.surface = EGL_NO_SURFACE;
    state.context = EGL_NO_CONTEXT;
    state.display = EGL_NO_DISPLAY;
    if (state.window){
        ANativeWindow_release(state.window);
        state.window = nullptr;
    }
    state.windowReady = false;
}

bool rendererCreateContext(){ return true; }
void rendererDestroyContext(){}
void rendererMakeCurrent(ImGuiViewport*){}
void rendererSwapBuffers(ImGuiViewport*){
    if (state.display != EGL_NO_DISPLAY && state.surface != EGL_NO_SURFACE)
        eglSwapBuffers(state.display, state.surface);
}
void rendererSetSwapInterval(int interval){
    if (state.display != EGL_NO_DISPLAY) eglSwapInterval(state.display, interval);
}
GLProc rendererGetProcAddress(const char* name){
    return reinterpret_cast<GLProc>(eglGetProcAddress(name));
}
bool rendererHasResetNotification(){ return false; }

RendererPlatform rendererPlatform(){
    RendererPlatform platform;
    platform.createContext = &rendererCreateContext;
    platform.destroyContext = &rendererDestroyContext;
    platform.makeCurrent = &rendererMakeCurrent;
    platform.swapBuffers = &rendererSwapBuffers;
    platform.setSwapInterval = &rendererSetSwapInterval;
    platform.getProcAddress = &rendererGetProcAddress;
    platform.hasResetNotification = &rendererHasResetNotification;
    return platform;
}

void setSoftKeyboard(bool show){
    if (!state.jniEnv || !state.app || !state.app->activity || !state.app->activity->clazz) return;
    JNIEnv* env = state.jniEnv;
    jobject activity = state.app->activity->clazz;
    jclass cls = env->GetObjectClass(activity);
    if (!cls) return;
    const char* name = show ? "showSoftKeyboard" : "hideSoftKeyboard";
    jmethodID method = env->GetMethodID(cls, name, "()V");
    if (method) env->CallVoidMethod(activity, method);
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(cls);
}

void requestEditorFrame(){
    if (state.editorCreated && state.windowReady && state.renderer && !state.shouldClose)
        Backend::getApp().requestFrame();
}

void syncWatchdogPause(bool forcePaused = false){
    const bool paused = forcePaused || state.backgrounded || !state.windowReady;
    if (state.watchdogPaused == paused) return;
    state.watchdogPaused = paused;
    diag::watchdog::setPaused(paused);
    logInfo("hang watchdog %s", paused ? "paused" : "resumed");
}

void resetInputForLifecycle(const char* reason){
    cancelAllTouches();
    touch.pendingClick = false;
    touch.pendingRelease = false;
    touch.pendingBackspaces = 0;
    touch.backspaceDown = false;
    {
        std::lock_guard<std::mutex> lock(pendingInput.mutex);
        pendingInput.text.clear();
        pendingInput.keys.clear();
        pendingInput.backspaces = 0;
    }
    if (ImGui::GetCurrentContext()){
        ImGuiIO& io = ImGui::GetIO();
        io.ClearInputKeys();
        io.ClearInputMouse();
        io.AddMouseButtonEvent(0, false);
        io.AddMouseButtonEvent(1, false);
        io.AddMouseButtonEvent(2, false);
        ImGui::ClearActiveID();
    }
    touch.keyboardShown = false;
    setSoftKeyboard(false);
    logInfo("input state reset (%s)", reason);
}

ImGuiKey androidKeyFromCode(int keyCode){
    switch (keyCode){
        case AKEYCODE_ENTER: return ImGuiKey_Enter;
        case AKEYCODE_DEL: return ImGuiKey_Backspace;
        case AKEYCODE_FORWARD_DEL: return ImGuiKey_Delete;
        case AKEYCODE_TAB: return ImGuiKey_Tab;
        case AKEYCODE_ESCAPE: return ImGuiKey_Escape;
        case AKEYCODE_DPAD_LEFT: return ImGuiKey_LeftArrow;
        case AKEYCODE_DPAD_RIGHT: return ImGuiKey_RightArrow;
        case AKEYCODE_DPAD_UP: return ImGuiKey_UpArrow;
        case AKEYCODE_DPAD_DOWN: return ImGuiKey_DownArrow;
        case AKEYCODE_MOVE_HOME: return ImGuiKey_Home;
        case AKEYCODE_MOVE_END: return ImGuiKey_End;
        default: return ImGuiKey_None;
    }
}

void androidNewFrame(){
    ImGui_ImplAndroid_NewFrame();
    ImGuiPlatformIO& platformIO = ImGui::GetPlatformIO();
    platformIO.Platform_GetWindowDpiScale = &androidWindowDpiScale;
    platformIO.Platform_GetWindowWorkAreaInsets = &androidWorkAreaInsets;
    ImGuiIO& io = ImGui::GetIO();

    std::string pendingText;
    std::vector<std::pair<int, bool>> pendingKeys;
    int pendingBackspaces = 0;
    {
        std::lock_guard<std::mutex> lock(pendingInput.mutex);
        pendingText.swap(pendingInput.text);
        pendingKeys.swap(pendingInput.keys);
        pendingBackspaces = pendingInput.backspaces;
        pendingInput.backspaces = 0;
    }
    if (!pendingText.empty()) io.AddInputCharactersUTF8(pendingText.c_str());
    for (const auto& key : pendingKeys){
        const ImGuiKey imguiKey = androidKeyFromCode(key.first);
        if (imguiKey != ImGuiKey_None) io.AddKeyEvent(imguiKey, key.second);
    }
    touch.pendingBackspaces += pendingBackspaces;
    if (touch.pendingBackspaces > 0){
        if (!touch.backspaceDown){
            io.AddKeyEvent(ImGuiKey_Backspace, true);
            touch.backspaceDown = true;
            touch.pendingBackspaces--;
        }else{
            io.AddKeyEvent(ImGuiKey_Backspace, false);
            touch.backspaceDown = false;
        }
    }else if (touch.backspaceDown){
        io.AddKeyEvent(ImGuiKey_Backspace, false);
        touch.backspaceDown = false;
    }
    const bool wantKeyboard = io.WantTextInput;
    if (wantKeyboard != touch.keyboardShown){
        touch.keyboardShown = wantKeyboard;
        setSoftKeyboard(wantKeyboard);
    }
    if (touch.pendingClick){
        io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
        io.AddMousePosEvent(touch.clickX, touch.clickY);
        io.AddMouseButtonEvent(0, true);
        touch.pendingClick = false;
        touch.pendingRelease = true;
    }else if (touch.pendingRelease){
        io.AddMouseButtonEvent(0, false);
        touch.pendingRelease = false;
    }
}

void androidOverlay(){
    const ImGuiIO& io = ImGui::GetIO();
    if (io.DisplaySize.x <= 0.0f || io.DisplaySize.y <= 0.0f) return;
    ImDrawList* drawList = ImGui::GetForegroundDrawList(ImGui::GetMainViewport());
    const MobileSceneLayout layout = getMobileSceneLayout();
    if (!layout.active) cancelJoystickTouches();
    else cancelCoveredJoystickTouches(layout);
    if (layout.active){
        const float radius = layout.joyRadius;
        drawList->PushClipRect(ImVec2(layout.viewX, layout.viewY),
                               ImVec2(layout.viewX + layout.viewWidth, layout.viewY + layout.viewHeight), true);
        // Only the translucent center knob is visible; the base ring and touch area stay invisible.
        const ImU32 tipColor = IM_COL32(26, 26, 26, 153);
        auto drawStick = [&](float baseX, float baseY, TouchPoint::Mode mode){
            float knobX = baseX;
            float knobY = baseY;
            for (int i = 0; i < touch.pointCount; i++){
                const TouchPoint& p = touch.points[i];
                if (p.mode != mode) continue;
                baseX = p.startX;
                baseY = p.startY;
                const float dx = p.x - p.startX;
                const float dy = p.y - p.startY;
                const float length = std::sqrt(dx * dx + dy * dy);
                const float scale = length > radius ? radius / length : 1.0f;
                knobX = baseX + dx * scale;
                knobY = baseY + dy * scale;
                break;
            }
            drawList->AddCircleFilled(ImVec2(knobX, knobY), radius * 0.5f, tipColor, 32);
        };
        if (isStickExposed(layout, layout.joyX, layout.joyY, layout.joyRadius))
            drawStick(layout.joyX, layout.joyY, TouchPoint::Mode::MoveStick);
        if (isStickExposed(layout, layout.flyX, layout.flyY, layout.joyRadius))
            drawStick(layout.flyX, layout.flyY, TouchPoint::Mode::FlyStick);
        drawList->PopClipRect();
    }

    if (touch.consoleOpen){
        const ImGuiViewport* viewport = ImGui::GetMainViewport();
        const ImVec2 workPos = viewport ? viewport->WorkPos : ImVec2(0.0f, 0.0f);
        const ImVec2 workSize = viewport ? viewport->WorkSize : ImVec2(io.DisplaySize.x, io.DisplaySize.y);
        ImGui::SetNextWindowPos(ImVec2(workPos.x + workSize.x * 0.16f, workPos.y + workSize.y * 0.12f), ImGuiCond_FirstUseEver);
        ImGui::SetNextWindowSize(ImVec2(std::min(Theme::dpi(720.0f), workSize.x * 0.72f), std::min(Theme::dpi(420.0f), workSize.y * 0.62f)), ImGuiCond_FirstUseEver);
        if (ImGui::Begin("Command Console", &touch.consoleOpen)){
            ImGui::TextUnformatted("MCP tools (same as the desktop CLI call). HTTP: adb forward tcp:47615 tcp:47615");
            ImGui::Separator();
            const bool submit = ImGui::InputText("##command", touch.consoleInput, sizeof(touch.consoleInput), ImGuiInputTextFlags_EnterReturnsTrue);
            ImGui::SameLine();
            if (ImGui::Button(ICON_FA_PLAY " Run") || submit) runConsoleCommand();
            ImGui::Separator();
            ImGui::TextWrapped("%s", touch.consoleOutput.c_str());
        }
        ImGui::End();
    }
}

void renderFrameReal(bool forceRedraw){
    if (!state.editorCreated || !state.windowReady || state.shouldClose) return;
    if (state.window){
        const int width = ANativeWindow_getWidth(state.window);
        const int height = ANativeWindow_getHeight(state.window);
        if (width != state.width || height != state.height)
            logInfo("window size changed: %dx%d -> %dx%d (focused=%d backgrounded=%d)",
                    state.width, state.height, width, height, state.focused ? 1 : 0, state.backgrounded ? 1 : 0);
        state.width = width;
        state.height = height;
    }
    bool redrawRequested = false;
    EditorFrameState frameState{redrawRequested};
    frameState.framePeriod = FRAME_PERIOD;
    frameState.forceRedraw = forceRedraw;
    frameState.focused = state.focused && !state.backgrounded;
    frameState.minimized = state.backgrounded;
    frameState.width = state.width;
    frameState.height = state.height;
    if (!state.editorFrame.run(frameState))
        state.shouldClose = true;
}

void cleanupFailedStartup(){
    if (state.editorCreated) return;
    if (state.renderer){
        state.renderer->shutdownImGui();
        state.renderer.reset();
    }
    if (state.androidImGuiInitialized){
        ImGui_ImplAndroid_Shutdown();
        state.androidImGuiInitialized = false;
    }
    if (ImGui::GetCurrentContext()){
        ImGui::DestroyContext();
    }
}

void createRendererAndStart(){
    App& app = Backend::getApp();
    logInfo("Starting editor renderer (editorCreated=%d)", state.editorCreated ? 1 : 0);

    if (!state.editorCreated){
        setEditorHost(&app);
        if (!ImGui::GetCurrentContext()){
            IMGUI_CHECKVERSION();
            ImGui::CreateContext();
            ImGuiIO& io = ImGui::GetIO();
            io.ConfigFlags &= ~ImGuiConfigFlags_ViewportsEnable;
            io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableGamepad;
        }
        ImGui_ImplAndroid_Init(state.window);
        state.androidImGuiInitialized = true;
        installAndroidClipboardCallbacks();
        appendJavaStartupLog("native: initializing editor windows");
        logInfo("Initializing editor windows and settings");
        app.setup();
        StatusBar::setToolSegment(&drawAndroidCliSegment);
        appendJavaStartupLog("native: editor windows ready");
        ImGui::GetIO().ConfigFlags &= ~ImGuiConfigFlags_ViewportsEnable;
        logInfo("Editor app setup complete");
    }

    state.renderer = std::make_unique<Renderer>();
    if (!state.renderer->init(rendererPlatform(), state.width, state.height, true)){
        appendJavaStartupLog("native: renderer init failed");
        logError("Renderer init failed");
        Out::error("Android renderer initialization failed");
        state.renderer.reset();
        cleanupFailedStartup();
        state.shouldClose = true;
        return;
    }
    appendJavaStartupLog("native: renderer initialized");
    logInfo("Editor renderer initialized");
    state.editorFrame.init(*state.renderer, app, &androidNewFrame);
    state.editorFrame.setOverlay(&androidOverlay);
    state.editorFrame.setAfterNewFrame(&androidAfterNewFrame);

    app.setLoadingPump([](bool render) {
        if (render && state.editorCreated && state.windowReady && !state.shouldClose)
            renderFrameReal(true);
    });

    if (!state.editorCreated){
        mcp::mcpLaunchOptions().httpPort = AppSettings::getMcpHttpEnabled() ? mcp::McpServer::DEFAULT_HTTP_PORT : 0;
        char program[] = "jasperengine-editor";
        char* argv[] = { program, nullptr };
        app.engineInit(1, argv);
        appendJavaStartupLog("native: engine initialized");
        logInfo("Engine initialized");
        app.engineViewLoaded();
        state.editorCreated = true;
        appendJavaStartupLog("native: editor view loaded");
        logInfo("Editor view loaded");
        app.loadStartupProject();
    }else{
        ImGui_ImplAndroid_Init(state.window);
        state.androidImGuiInitialized = true;
        installAndroidClipboardCallbacks();
        app.engineViewLoaded();
    }

    app.setWakeCallback([]() {
        if (state.app && state.app->looper) ALooper_wake(state.app->looper);
    });
    appendJavaStartupLog("native: editor ready");
    logInfo("Android editor ready");
}

void destroyRenderer(bool viewLost){
    if (state.renderer){
        state.renderer->shutdownImGui();
        state.renderer.reset();
    }
    if (state.editorCreated && viewLost){
        if (state.androidImGuiInitialized){
            ImGui_ImplAndroid_Shutdown();
            state.androidImGuiInitialized = false;
        }
        Backend::getApp().engineViewDestroyed();
    }
}

const char* appCommandName(int32_t command){
    switch (command){
        case APP_CMD_INPUT_CHANGED: return "INPUT_CHANGED";
        case APP_CMD_INIT_WINDOW: return "INIT_WINDOW";
        case APP_CMD_TERM_WINDOW: return "TERM_WINDOW";
        case APP_CMD_WINDOW_RESIZED: return "WINDOW_RESIZED";
        case APP_CMD_WINDOW_REDRAW_NEEDED: return "WINDOW_REDRAW_NEEDED";
        case APP_CMD_CONTENT_RECT_CHANGED: return "CONTENT_RECT_CHANGED";
        case APP_CMD_GAINED_FOCUS: return "GAINED_FOCUS";
        case APP_CMD_LOST_FOCUS: return "LOST_FOCUS";
        case APP_CMD_CONFIG_CHANGED: return "CONFIG_CHANGED";
        case APP_CMD_LOW_MEMORY: return "LOW_MEMORY";
        case APP_CMD_START: return "START";
        case APP_CMD_RESUME: return "RESUME";
        case APP_CMD_SAVE_STATE: return "SAVE_STATE";
        case APP_CMD_PAUSE: return "PAUSE";
        case APP_CMD_STOP: return "STOP";
        case APP_CMD_DESTROY: return "DESTROY";
        default: return "UNKNOWN";
    }
}

void handleCommand(struct android_app* app, int32_t command){
    logInfo("APP_CMD %s (%d) windowReady=%d focused=%d backgrounded=%d",
            appCommandName(command), command, state.windowReady ? 1 : 0, state.focused ? 1 : 0, state.backgrounded ? 1 : 0);
    switch (command){
        case APP_CMD_INIT_WINDOW:
            logInfo("APP_CMD_INIT_WINDOW window=%p", static_cast<void*>(app->window));
            if (!app->window) break;
            appendJavaStartupLog("native: window available");
            if (!createEglSurface(app)){
                appendJavaStartupLog("native: EGL surface failed");
                destroyEglSurface();
                state.shouldClose = true;
                break;
            }
            appendJavaStartupLog("native: EGL surface ready");
            if (!state.renderer){
                try{
                    createRendererAndStart();
                }catch (const std::exception& e){
                    char message[1024];
                    std::snprintf(message, sizeof(message), "native: startup exception: %s", e.what());
                    appendJavaStartupLog(message);
                    logError("Startup exception: %s", e.what());
                    Out::error("Android startup exception: %s", e.what());
                    cleanupFailedStartup();
                    state.shouldClose = true;
                }catch (...){
                    appendJavaStartupLog("native: startup exception: unknown");
                    logError("Startup exception: unknown");
                    Out::error("Android startup exception: unknown");
                    cleanupFailedStartup();
                    state.shouldClose = true;
                }
            }else{
                Backend::getApp().engineViewLoaded();
            }
            syncWatchdogPause();
            requestEditorFrame();
            break;
        case APP_CMD_TERM_WINDOW:
            logInfo("APP_CMD_TERM_WINDOW");
            syncWatchdogPause(true);
            resetInputForLifecycle("window destroyed");
            destroyRenderer(true);
            destroyEglSurface();
            syncWatchdogPause();
            break;
        case APP_CMD_WINDOW_RESIZED:
            if (app->window){
                logInfo("APP_CMD_WINDOW_RESIZED window=%dx%d", ANativeWindow_getWidth(app->window), ANativeWindow_getHeight(app->window));
            }
            requestEditorFrame();
            break;
        case APP_CMD_WINDOW_REDRAW_NEEDED:
            requestEditorFrame();
            break;
        case APP_CMD_CONTENT_RECT_CHANGED:
            logInfo("APP_CMD_CONTENT_RECT_CHANGED rect=%d,%d,%d,%d window=%dx%d", static_cast<int>(app->contentRect.left),
                    static_cast<int>(app->contentRect.top), static_cast<int>(app->contentRect.right), static_cast<int>(app->contentRect.bottom),
                    app->window ? ANativeWindow_getWidth(app->window) : 0, app->window ? ANativeWindow_getHeight(app->window) : 0);
            requestEditorFrame();
            break;
        case APP_CMD_GAINED_FOCUS:
            state.focused = true;
            if (ImGui::GetCurrentContext()) ImGui::GetIO().AddFocusEvent(true);
            syncWatchdogPause();
            requestEditorFrame();
            break;
        case APP_CMD_LOST_FOCUS:
            state.focused = false;
            if (ImGui::GetCurrentContext()) ImGui::GetIO().AddFocusEvent(false);
            resetInputForLifecycle("focus lost");
            break;
        case APP_CMD_CONFIG_CHANGED:
            requestEditorFrame();
            break;
        case APP_CMD_RESUME:
            state.backgrounded = false;
            state.focused = true;
            if (ImGui::GetCurrentContext()) ImGui::GetIO().AddFocusEvent(true);
            syncWatchdogPause();
            requestEditorFrame();
            break;
        case APP_CMD_PAUSE:
            state.backgrounded = true;
            state.focused = false;
            if (ImGui::GetCurrentContext()) ImGui::GetIO().AddFocusEvent(false);
            syncWatchdogPause();
            resetInputForLifecycle("pause");
            break;
        case APP_CMD_STOP:
            state.backgrounded = true;
            state.focused = false;
            if (ImGui::GetCurrentContext()) ImGui::GetIO().AddFocusEvent(false);
            syncWatchdogPause();
            resetInputForLifecycle("stop");
            break;
        case APP_CMD_DESTROY:
            logInfo("APP_CMD_DESTROY");
            state.backgrounded = true;
            syncWatchdogPause();
            state.shouldClose = true;
            break;
        default:
            break;
    }
}

int32_t handleInput(struct android_app* app, AInputEvent* event){
    if (!state.editorCreated) return 0;
    if (state.backgrounded || !state.focused) return 1;
    if (AInputEvent_getType(event) != AINPUT_EVENT_TYPE_MOTION)
        return ImGui_ImplAndroid_HandleInputEvent(event);

    int32_t action = AMotionEvent_getAction(event);
    const int32_t pointerIndex = (action & AMOTION_EVENT_ACTION_POINTER_INDEX_MASK) >> AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;
    action &= AMOTION_EVENT_ACTION_MASK;

    if (action == AMOTION_EVENT_ACTION_DOWN && pointerIndex == 0){
        const ImGuiIO& io = ImGui::GetIO();
        logInfo("touch down x=%.1f y=%.1f window=%dx%d display=%.0fx%.0f contentRect=%d,%d,%d,%d",
                AMotionEvent_getX(event, 0), AMotionEvent_getY(event, 0), state.width, state.height,
                io.DisplaySize.x, io.DisplaySize.y, static_cast<int>(app->contentRect.left), static_cast<int>(app->contentRect.top),
                static_cast<int>(app->contentRect.right), static_cast<int>(app->contentRect.bottom));
    }

    if (action == AMOTION_EVENT_ACTION_DOWN || action == AMOTION_EVENT_ACTION_POINTER_DOWN){
        const int32_t id = AMotionEvent_getPointerId(event, pointerIndex);
        const float x = AMotionEvent_getX(event, pointerIndex);
        const float y = AMotionEvent_getY(event, pointerIndex);
        const MobileSceneLayout layout = getMobileSceneLayout();
        if (inMoveJoystick(layout, x, y)){
            TouchPoint* p = addTouch(id, x, y, TouchPoint::Mode::MoveStick);
            if (p) updateMoveJoystick(*p, layout.joyRadius);
            return 1;
        }
        if (inFlyJoystick(layout, x, y)){
            TouchPoint* p = addTouch(id, x, y, TouchPoint::Mode::FlyStick);
            if (p) updateFlyJoystick(*p, layout.joyRadius);
            return 1;
        }
        if (inCameraZone(layout, x, y)){
            TouchPoint* p = addTouch(id, x, y, TouchPoint::Mode::ScenePending);
            if (p){
                p->hoverFrame = touch.frameSerial;
                ImGuiIO& io = ImGui::GetIO();
                io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
                io.AddMousePosEvent(x, y);
            }
            return 1;
        }
        if (!uiScroll.candidate && !uiScroll.scrolling && !uiScroll.scrollbarDrag){
            uiScroll = TouchScrollState{};
            if (onScrollbarAt(x, y)){
                // ImGui owns scrollbar drags: keep Hold/drag alive instead of turning it into a swipe.
                uiScroll.pointerId = id;
                uiScroll.scrollbarDrag = true;
            }else if (!inWindowTitleBar(x, y)){
                // Window title bars are dragged to move the window; a scroll candidate would cancel
                // ImGui's MovingWindow. Content-area swipes still become scrolls below.
                uiScroll.pointerId = id;
                uiScroll.candidate = true;
                uiScroll.startFrame = touch.frameSerial;
                uiScroll.startX = uiScroll.x = x;
                uiScroll.startY = uiScroll.y = y;
            }
        }
        return ImGui_ImplAndroid_HandleInputEvent(event);
    }

    if (action == AMOTION_EVENT_ACTION_MOVE){
        const size_t count = AMotionEvent_getPointerCount(event);
        const MobileSceneLayout layout = getMobileSceneLayout();
        bool handled = false;
        bool scrollPointerMoved = false;
        for (size_t i = 0; i < count; i++){
            const int32_t id = AMotionEvent_getPointerId(event, i);
            const float x = AMotionEvent_getX(event, i);
            const float y = AMotionEvent_getY(event, i);
            if ((uiScroll.candidate || uiScroll.scrolling) && id == uiScroll.pointerId){
                uiScroll.x = x;
                uiScroll.y = y;
                if (uiScroll.scrolling) scrollPointerMoved = true;
            }
            TouchPoint* p = findTouch(id);
            if (!p) continue;
            handled = true;
            p->x = x;
            p->y = y;
            if (p->mode == TouchPoint::Mode::MoveStick &&
                (!layout.active || !isStickExposed(layout, layout.joyX, layout.joyY, layout.joyRadius))){
                removeTouch(id);
                clearMoveJoystick();
                continue;
            }else if (p->mode == TouchPoint::Mode::FlyStick &&
                     (!layout.active || !isStickExposed(layout, layout.flyX, layout.flyY, layout.joyRadius))){
                removeTouch(id);
                clearFlyJoystick();
                continue;
            }else if (p->mode == TouchPoint::Mode::MoveStick){
                updateMoveJoystick(*p, layout.joyRadius);
            }else if (p->mode == TouchPoint::Mode::FlyStick){
                updateFlyJoystick(*p, layout.joyRadius);
            }else if (p->mode == TouchPoint::Mode::ScenePending){
                // Wait for the hover frame that the touch-down position requested.
                if (touch.frameSerial <= p->hoverFrame) continue;
                tryStartSceneDrag(*p);
            }else if (p->dragStarted){
                ImGuiIO& io = ImGui::GetIO();
                io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
                io.AddMousePosEvent(p->x, p->y);
            }
        }
        if (scrollPointerMoved || handled) return 1;
        return ImGui_ImplAndroid_HandleInputEvent(event);
    }

    if (action == AMOTION_EVENT_ACTION_UP || action == AMOTION_EVENT_ACTION_POINTER_UP){
        const int32_t id = AMotionEvent_getPointerId(event, pointerIndex);
        const float x = AMotionEvent_getX(event, pointerIndex);
        const float y = AMotionEvent_getY(event, pointerIndex);
        if ((uiScroll.scrolling || uiScroll.candidate || uiScroll.scrollbarDrag) && id == uiScroll.pointerId){
            if (uiScroll.scrolling){
                uiScroll.x = x;
                uiScroll.y = y;
                resetTouchScroll();
                return 1;
            }
            resetTouchScroll();
            return ImGui_ImplAndroid_HandleInputEvent(event);
        }
        TouchPoint* p = findTouch(id);
        if (p){
            p->x = x;
            p->y = y;
            if (p->mode == TouchPoint::Mode::MoveStick){
                clearMoveJoystick();
            }else if (p->mode == TouchPoint::Mode::FlyStick){
                clearFlyJoystick();
            }else if (p->mode == TouchPoint::Mode::SceneGizmo){
                if (p->dragStarted) endGizmoDrag(*p);
                else queueClick(*p);
            }else if (p->mode == TouchPoint::Mode::SceneCamera){
                if (p->dragStarted) endCameraDrag(*p);
                else queueClick(*p);
            }else if (p->mode == TouchPoint::Mode::ScenePending){
                const float dx = p->x - p->startX;
                const float dy = p->y - p->startY;
                const float slop = 10.0f * androidControlScale();
                if (dx * dx + dy * dy <= slop * slop) queueClick(*p);
            }
            removeTouch(id);
            return 1;
        }
        return ImGui_ImplAndroid_HandleInputEvent(event);
    }

    if (action == AMOTION_EVENT_ACTION_CANCEL){
        cancelAllTouches();
        touch.pendingClick = false;
        touch.pendingRelease = false;
        if (ImGui::GetCurrentContext()){
            ImGuiIO& io = ImGui::GetIO();
            io.AddMouseButtonEvent(0, false);
            io.AddMouseButtonEvent(1, false);
            io.AddMouseButtonEvent(2, false);
            ImGui::ClearActiveID();
        }
        logInfo("touch input cancelled");
        return 1;
    }
    return ImGui_ImplAndroid_HandleInputEvent(event);
}

} // namespace

extern "C" JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM*, void*){
    __android_log_print(ANDROID_LOG_INFO, LOG_TAG, "JNI_OnLoad");
    return JNI_VERSION_1_6;
}

extern "C" JNIEXPORT void JNICALL Java_com_jaspergameengine_editor_EditorActivity_nativeCommitText(JNIEnv* env, jclass, jstring text){
    if (!env || !text) return;
    const char* utf8 = env->GetStringUTFChars(text, nullptr);
    if (!utf8) return;
    {
        std::lock_guard<std::mutex> lock(pendingInput.mutex);
        pendingInput.text += utf8;
    }
    env->ReleaseStringUTFChars(text, utf8);
}

extern "C" JNIEXPORT void JNICALL Java_com_jaspergameengine_editor_EditorActivity_nativeDeleteBackward(JNIEnv*, jclass, jint count){
    if (count <= 0) return;
    std::lock_guard<std::mutex> lock(pendingInput.mutex);
    pendingInput.backspaces += count;
}

extern "C" JNIEXPORT void JNICALL Java_com_jaspergameengine_editor_EditorActivity_nativeKeyEvent(JNIEnv*, jclass, jint keyCode, jboolean down){
    std::lock_guard<std::mutex> lock(pendingInput.mutex);
    pendingInput.keys.emplace_back(static_cast<int>(keyCode), down != 0);
}

extern "C" JNIEXPORT void JNICALL Java_com_jaspergameengine_editor_EditorActivity_nativeSetExternalLogDirectory(JNIEnv* env, jclass, jstring directory){
    if (!env || !directory) return;
    const char* utf8 = env->GetStringUTFChars(directory, nullptr);
    if (!utf8) return;
    configureExternalLogDirectory(utf8);
    env->ReleaseStringUTFChars(directory, utf8);
}

extern "C" JNIEXPORT void JNICALL Java_com_jaspergameengine_editor_EditorActivity_nativeSetDocumentsDirectory(JNIEnv* env, jclass, jstring directory){
    if (!env || !directory) return;
    const char* utf8 = env->GetStringUTFChars(directory, nullptr);
    if (!utf8) return;
    if (*utf8){
        setenv("JASPERENGINE_DOCUMENTS_DIR", utf8, 1);
        logInfo("Documents directory: %s", utf8);
    }
    env->ReleaseStringUTFChars(directory, utf8);
}

extern "C" JNIEXPORT void JNICALL Java_com_jaspergameengine_editor_EditorActivity_nativeSetDisplayDensity(JNIEnv*, jclass, jfloat density){
    if (!std::isfinite(density) || density <= 0.0f) return;
    const float clamped = std::clamp(density, 1.0f, 2.0f);
    {
        std::lock_guard<std::mutex> lock(state.displayMutex);
        state.uiDensity = clamped;
    }
    logInfo("display density=%.2f (clamped=%.2f)", density, clamped);
}

extern "C" JNIEXPORT void JNICALL Java_com_jaspergameengine_editor_EditorActivity_nativeStopMcp(JNIEnv*, jclass){
    getEditorHost().enqueueMainThreadTask([]() {
        mcp::McpServer::get().stopHttpFromNotification();
    });
}

extern "C" JNIEXPORT void JNICALL Java_com_jaspergameengine_editor_EditorActivity_nativeSetDisplayInsets(JNIEnv*, jclass, jint left, jint top, jint right, jint bottom){
    {
        std::lock_guard<std::mutex> lock(state.displayMutex);
        state.insetLeft = std::max(0, static_cast<int>(left));
        state.insetTop = std::max(0, static_cast<int>(top));
        state.insetRight = std::max(0, static_cast<int>(right));
        state.insetBottom = std::max(0, static_cast<int>(bottom));
    }
    logInfo("display insets=%d,%d,%d,%d", static_cast<int>(left), static_cast<int>(top), static_cast<int>(right), static_cast<int>(bottom));
}

namespace jasperengine::editor::mcp{

void androidMcpNotificationOn(int port){
    if (!state.jniEnv || !state.app || !state.app->activity || !state.app->activity->clazz) return;
    JNIEnv* env = state.jniEnv;
    if (env->ExceptionCheck()) env->ExceptionClear();
    jobject activity = state.app->activity->clazz;
    jclass cls = env->GetObjectClass(activity);
    if (!cls) return;
    jmethodID start = env->GetMethodID(cls, "startMcpService", "(ILjava/lang/String;)V");
    if (!start){
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(cls);
        return;
    }
    const std::string url = McpServer::httpUrl(port, AppSettings::getMcpHttpAllowLan());
    jstring jUrl = env->NewStringUTF(url.c_str());
    if (jUrl){
        env->CallVoidMethod(activity, start, static_cast<jint>(port), jUrl);
        env->DeleteLocalRef(jUrl);
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(cls);
}

void androidMcpNotificationOff(){
    if (!state.jniEnv || !state.app || !state.app->activity || !state.app->activity->clazz) return;
    JNIEnv* env = state.jniEnv;
    if (env->ExceptionCheck()) env->ExceptionClear();
    jobject activity = state.app->activity->clazz;
    jclass cls = env->GetObjectClass(activity);
    if (!cls) return;
    jmethodID stop = env->GetMethodID(cls, "stopMcpService", "()V");
    if (!stop){
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(cls);
        return;
    }
    env->CallVoidMethod(activity, stop);
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(cls);
}

} // namespace jasperengine::editor::mcp

namespace jasperengine::editor{

bool androidSaveTextFileToDownloads(const std::string& fileName, const std::string& text,
                                    std::string& savedLocation, std::string& error){
    savedLocation.clear();
    error.clear();
    if (!state.jniEnv || !state.app || !state.app->activity || !state.app->activity->clazz){
        error = "The Android activity is not ready";
        return false;
    }
    JNIEnv* env = state.jniEnv;
    if (env->ExceptionCheck()) env->ExceptionClear();
    jobject activity = state.app->activity->clazz;
    jclass cls = env->GetObjectClass(activity);
    if (!cls){
        error = "Could not access the Android activity";
        return false;
    }
    jmethodID save = env->GetMethodID(cls, "saveTextFileToDownloads", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;");
    if (!save){
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(cls);
        error = "The Android file export bridge is unavailable";
        return false;
    }
    jstring jName = env->NewStringUTF(fileName.c_str());
    jstring jText = env->NewStringUTF(text.c_str());
    if (!jName || !jText){
        if (jName) env->DeleteLocalRef(jName);
        if (jText) env->DeleteLocalRef(jText);
        env->DeleteLocalRef(cls);
        if (env->ExceptionCheck()) env->ExceptionClear();
        error = "Could not allocate the export text";
        return false;
    }
    auto result = static_cast<jstring>(env->CallObjectMethod(activity, save, jName, jText));
    env->DeleteLocalRef(jName);
    env->DeleteLocalRef(jText);
    bool ok = false;
    if (env->ExceptionCheck()){
        env->ExceptionClear();
    } else if (result){
        const char* utf8 = env->GetStringUTFChars(result, nullptr);
        if (utf8){
            savedLocation = utf8;
            env->ReleaseStringUTFChars(result, utf8);
            ok = !savedLocation.empty();
        }
        env->DeleteLocalRef(result);
    }
    env->DeleteLocalRef(cls);
    if (!ok){
        error = "Could not save to Downloads";
    }
    return ok;
}

void runAndroidEditor(struct android_app* app){
    logInfo("android_main entered");
    Out::startLogging();
    Out::info("Android editor starting");
    state.app = app;
    state.shouldClose = false;
    app->onAppCmd = handleCommand;
    app->onInputEvent = handleInput;

    if (app->activity && app->activity->vm){
        if (app->activity->vm->GetEnv(reinterpret_cast<void**>(&state.jniEnv), JNI_VERSION_1_6) != JNI_OK){
            if (app->activity->vm->AttachCurrentThread(&state.jniEnv, nullptr) == JNI_OK)
                state.jniAttached = true;
        }
    }
    appendJavaStartupLog("native: android_main entered");

    const char* dataPath = app->activity ? app->activity->internalDataPath : nullptr;
    if (dataPath && *dataPath){
        setenv("HOME", dataPath, 1);
        setenv("XDG_CONFIG_HOME", dataPath, 1);
        chdir(dataPath);
        std::error_code ec;
        const std::filesystem::path configDirectory = std::filesystem::path(dataPath) / "jasperengine";
        std::filesystem::create_directories(configDirectory, ec);
        {
            std::lock_guard<std::mutex> lock(logPathMutex);
            internalLogFilePath = (configDirectory / "editor.log").string();
            if (externalLogDirectory.empty()){
                Out::setLogFile(internalLogFilePath);
            }
        }
        logInfo("internalDataPath=%s", dataPath);
        appendJavaStartupLog("native: internal paths ready");
    }

    std::string externalDirectory = queryExternalLogDirectoryFromJava();
    if (!externalDirectory.empty()){
        configureExternalLogDirectory(externalDirectory);
        appendJavaStartupLog("native: external log directory ready");
    } else {
        logInfo("All-files storage access not granted yet; logging internally and waiting for permission");
        appendJavaStartupLog("native: waiting for storage permission");
    }

    const std::string documentsDirectory = queryDocumentsDirectoryFromJava();
    if (!documentsDirectory.empty()){
        setenv("JASPERENGINE_DOCUMENTS_DIR", documentsDirectory.c_str(), 1);
        appendJavaStartupLog("native: documents directory ready");
    }

    while (!state.shouldClose && app->destroyRequested == 0){
        int events = 0;
        struct android_poll_source* source = nullptr;
        while (ALooper_pollOnce(state.editorCreated && state.windowReady ? 0 : -1, nullptr, &events, reinterpret_cast<void**>(&source)) >= 0){
            if (source) source->process(app, source);
            if (app->destroyRequested != 0 || state.shouldClose) break;
        }
        if (state.shouldClose || app->destroyRequested != 0) break;
        if (state.editorCreated && !state.windowReady) {
            try{
                Backend::getApp().processMainThreadTasks();
                mcp::McpServer::get().tick();
            }catch (const std::exception& e){
                logError("Background task exception: %s", e.what());
                Out::error("Android background task exception: %s", e.what());
            }catch (...){
                logError("Background task exception: unknown");
                Out::error("Android background task exception: unknown");
            }
        }
        if (state.editorCreated && state.windowReady && state.renderer){
            try{
                App& editorApp = Backend::getApp();
                editorApp.beforeFrame();
                if (state.shouldClose) break;
                renderFrameReal(false);
                if (editorApp.consumeBenchmarkExit()) state.shouldClose = true;
            }catch (const std::exception& e){
                logError("Frame exception: %s", e.what());
                Out::error("Android frame exception: %s", e.what());
                state.shouldClose = true;
            }catch (...){
                logError("Frame exception: unknown");
                Out::error("Android frame exception: unknown");
                state.shouldClose = true;
            }
        }
    }

    if (state.editorCreated){
        App& editorApp = Backend::getApp();
        editorApp.shutdownBackgroundWork();
        editorApp.engineViewDestroyed();
        destroyRenderer(false);
        if (state.androidImGuiInitialized){
            ImGui_ImplAndroid_Shutdown();
            state.androidImGuiInitialized = false;
        }
        if (ImGui::GetCurrentContext()) ImGui::DestroyContext();
        editorApp.engineShutdown();
    }else{
        cleanupFailedStartup();
    }
    setSoftKeyboard(false);
    if (state.jniAttached && app->activity && app->activity->vm){
        app->activity->vm->DetachCurrentThread();
        state.jniAttached = false;
    }
    state.jniEnv = nullptr;
    destroyEglSurface();
    Out::info("Android editor exited");
    Out::stopLogging();
}

} // namespace jasperengine::editor

// The real Backend methods used by the shared editor code. The desktop backends define
// their own in BackendLinux.cpp / BackendWin.cpp / BackendMac.mm.
namespace jasperengine::editor{

int Backend::init(int, char**){
    return -1;
}

App& Backend::getApp(){
    static App* app = new App();
    return *app;
}

void Backend::disableMouseCursor(){
    ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
}

void Backend::enableMouseCursor(){
    ImGui::GetIO().ConfigFlags &= ~ImGuiConfigFlags_NoMouseCursorChange;
}

void Backend::setMouseControlSuspended(bool){}
void Backend::setMouseMode(MouseMode){}
void Backend::setGameCursorInSceneRect(bool){}
void Backend::closeWindow(){ state.shouldClose = true; }
float Backend::penPressure(){ return -1.0f; }
bool Backend::isRunningOnWayland(){ return false; }

ImVec2 Backend::sceneRenderScale(ImVec2 framebufferScale, float dpiScale){
    if (framebufferScale.x <= 0.0f) framebufferScale.x = 1.0f;
    if (framebufferScale.y <= 0.0f) framebufferScale.y = 1.0f;
    if (dpiScale > framebufferScale.x) framebufferScale.x = dpiScale;
    if (dpiScale > framebufferScale.y) framebufferScale.y = dpiScale;
    return framebufferScale;
}

float Backend::setMainMenu(const PlatformMenuModel&, PlatformMenuCallback){
    return 0.0f;
}

bool Backend::nativeMenuHandlesKeyEquivalents(){ return false; }

ImTextureID Backend::getImGuiTexture(TextureRender* texture){
    if (!texture || !texture->isCreated() || !state.renderer) return ImTextureID{};
    return state.renderer->getTexture(texture);
}

#if defined(SOKOL_VULKAN) || defined(SOKOL_METAL)
sg_environment Backend::getSokolEnvironment(){ return {}; }
sg_swapchain Backend::getSokolSwapchain(){ return {}; }
#endif
void Backend::updateWindowTitle(const std::string&){}
void* Backend::getNFDWindowHandle(){ return nullptr; }

} // namespace jasperengine::editor
