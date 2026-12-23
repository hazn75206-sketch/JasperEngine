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
#include "renderer/Renderer.h"
#include "mcp/McpServer.h"
#include "mcp/McpCall.h"
#include "json.hpp"

#include "imgui.h"
#include "imgui_impl_android.h"

#include <android/input.h>
#include <android/keycodes.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android_native_app_glue.h>
#include <jni.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <exception>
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
    int width = 1;
    int height = 1;
    JNIEnv* jniEnv = nullptr;
    bool jniAttached = false;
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
    enum class Mode{ Joystick, Camera } mode = Mode::Camera;
    float startX = 0.0f;
    float startY = 0.0f;
    float x = 0.0f;
    float y = 0.0f;
    bool cameraDragging = false;
};

struct TouchState{
    TouchPoint points[8];
    int pointCount = 0;
    bool joyForward = false;
    bool joyBack = false;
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

TouchState touch;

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

void setJoystickKeys(bool forward, bool back){
    ImGuiIO& io = ImGui::GetIO();
    if (forward != touch.joyForward){
        io.AddKeyEvent(ImGuiKey_W, forward);
        touch.joyForward = forward;
    }
    if (back != touch.joyBack){
        io.AddKeyEvent(ImGuiKey_S, back);
        touch.joyBack = back;
    }
}

void updateJoystick(const TouchPoint& p){
    const float radius = std::max(60.0f, std::min(state.width, state.height) * 0.11f);
    const float dy = p.startY - p.y;
    const float deadZone = radius * 0.25f;
    setJoystickKeys(dy > deadZone, dy < -deadZone);
}

bool inJoystickZone(float x, float y){
    return x < state.width * 0.42f && y > state.height * 0.48f;
}

bool inCameraZone(float x, float y){
    return x > state.width * 0.38f && y > state.height * 0.08f;
}

void beginCameraDrag(TouchPoint& p){
    ImGuiIO& io = ImGui::GetIO();
    io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
    io.AddMousePosEvent(p.startX, p.startY);
    io.AddMouseButtonEvent(1, true);
    p.cameraDragging = true;
}

void endCameraDrag(TouchPoint& p){
    if (!p.cameraDragging) return;
    ImGuiIO& io = ImGui::GetIO();
    io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
    io.AddMousePosEvent(p.x, p.y);
    io.AddMouseButtonEvent(1, false);
    p.cameraDragging = false;
}

void queueClick(const TouchPoint& p){
    touch.pendingClick = true;
    touch.clickX = p.startX;
    touch.clickY = p.startY;
}

void cancelAllTouches(){
    for (int i = 0; i < touch.pointCount; i++){
        if (touch.points[i].mode == TouchPoint::Mode::Camera)
            endCameraDrag(touch.points[i]);
    }
    touch.pointCount = 0;
    setJoystickKeys(false, false);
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

void logInfo(const char* message){
    __android_log_print(ANDROID_LOG_INFO, LOG_TAG, "%s", message);
}

bool createEglSurface(struct android_app* app){
    if (!app || !app->window) return false;

    state.app = app;
    state.window = app->window;
    ANativeWindow_acquire(state.window);

    state.display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (state.display == EGL_NO_DISPLAY){
        __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, "eglGetDisplay failed");
        return false;
    }
    if (!eglInitialize(state.display, nullptr, nullptr)){
        __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, "eglInitialize failed");
        return false;
    }

    const EGLint configAttribs[] = {
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8, EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8,
        EGL_NONE
    };
    EGLConfig config = nullptr;
    EGLint numConfigs = 0;
    if (!eglChooseConfig(state.display, configAttribs, &config, 1, &numConfigs) || numConfigs == 0){
        __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, "eglChooseConfig failed");
        return false;
    }

    EGLint nativeVisual = 0;
    eglGetConfigAttrib(state.display, config, EGL_NATIVE_VISUAL_ID, &nativeVisual);
    ANativeWindow_setBuffersGeometry(state.window, 0, 0, nativeVisual);

    const EGLint contextAttribs[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    state.context = eglCreateContext(state.display, config, EGL_NO_CONTEXT, contextAttribs);
    if (state.context == EGL_NO_CONTEXT){
        __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, "eglCreateContext failed");
        return false;
    }
    state.surface = eglCreateWindowSurface(state.display, config, state.window, nullptr);
    if (state.surface == EGL_NO_SURFACE){
        __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, "eglCreateWindowSurface failed");
        return false;
    }
    if (!eglMakeCurrent(state.display, state.surface, state.surface, state.context)){
        __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, "eglMakeCurrent failed");
        return false;
    }
    eglSwapInterval(state.display, 1);
    state.width = ANativeWindow_getWidth(state.window);
    state.height = ANativeWindow_getHeight(state.window);
    state.windowReady = true;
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
    ImDrawList* drawList = ImGui::GetForegroundDrawList();
    const float radius = std::max(60.0f, std::min(state.width, state.height) * 0.11f);
    float baseX = std::min(state.width * 0.17f, radius * 1.6f);
    float baseY = state.height - std::min(state.height * 0.22f, radius * 1.9f);
    float knobX = baseX;
    float knobY = baseY;
    bool active = false;
    for (int i = 0; i < touch.pointCount; i++){
        const TouchPoint& p = touch.points[i];
        if (p.mode != TouchPoint::Mode::Joystick) continue;
        active = true;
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
    const ImU32 baseColor = active ? IM_COL32(255, 255, 255, 90) : IM_COL32(255, 255, 255, 38);
    const ImU32 ringColor = active ? IM_COL32(255, 255, 255, 150) : IM_COL32(255, 255, 255, 70);
    const ImU32 knobColor = active ? IM_COL32(255, 255, 255, 210) : IM_COL32(255, 255, 255, 100);
    drawList->AddCircleFilled(ImVec2(baseX, baseY), radius, baseColor, 48);
    drawList->AddCircle(ImVec2(baseX, baseY), radius, ringColor, 48, 3.0f);
    drawList->AddCircleFilled(ImVec2(knobX, knobY), radius * 0.36f, knobColor, 32);
    drawList->AddText(ImVec2(baseX - 8.0f, baseY - radius - 26.0f), IM_COL32(255, 255, 255, 180), "MOVE");
    drawList->AddText(ImVec2(state.width * 0.52f, state.height - 38.0f), IM_COL32(255, 255, 255, 110), "Swipe right to look");

    ImGui::SetNextWindowPos(ImVec2(state.width - 92.0f, 8.0f), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.45f);
    if (ImGui::Begin("##android_tools", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings)){
        if (ImGui::Button(touch.consoleOpen ? "CLI v" : "CLI >")) touch.consoleOpen = !touch.consoleOpen;
    }
    ImGui::End();

    if (touch.consoleOpen){
        ImGui::SetNextWindowPos(ImVec2(std::max(20.0f, state.width * 0.18f), std::max(40.0f, state.height * 0.12f)), ImGuiCond_FirstUseEver);
        ImGui::SetNextWindowSize(ImVec2(std::min(720.0f, state.width * 0.64f), std::min(420.0f, state.height * 0.55f)), ImGuiCond_FirstUseEver);
        if (ImGui::Begin("Command Console", &touch.consoleOpen)){
            ImGui::TextUnformatted("MCP tools (same as the desktop CLI call). HTTP: adb forward tcp:47615 tcp:47615");
            ImGui::Separator();
            const bool submit = ImGui::InputText("##command", touch.consoleInput, sizeof(touch.consoleInput), ImGuiInputTextFlags_EnterReturnsTrue);
            ImGui::SameLine();
            if (ImGui::Button("Run") || submit) runConsoleCommand();
            ImGui::Separator();
            ImGui::TextWrapped("%s", touch.consoleOutput.c_str());
        }
        ImGui::End();
    }
}

void renderFrameReal(bool forceRedraw){
    if (!state.editorCreated || !state.windowReady || state.shouldClose) return;
    if (state.window){
        state.width = ANativeWindow_getWidth(state.window);
        state.height = ANativeWindow_getHeight(state.window);
    }
    bool redrawRequested = false;
    EditorFrameState frameState{redrawRequested};
    frameState.framePeriod = FRAME_PERIOD;
    frameState.forceRedraw = forceRedraw;
    frameState.focused = true;
    frameState.minimized = false;
    frameState.width = state.width;
    frameState.height = state.height;
    if (!state.editorFrame.run(frameState))
        state.shouldClose = true;
}

void createRendererAndStart(){
    App& app = Backend::getApp();
    if (!state.editorCreated && !ImGui::GetCurrentContext()){
        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.ConfigFlags &= ~ImGuiConfigFlags_ViewportsEnable;
        io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableGamepad;
    }

    state.renderer = std::make_unique<Renderer>();
    if (!state.renderer->init(rendererPlatform(), state.width, state.height, true)){
        __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, "Renderer init failed");
        state.renderer.reset();
        if (!state.editorCreated && ImGui::GetCurrentContext()) ImGui::DestroyContext();
        state.shouldClose = true;
        return;
    }
    state.editorFrame.init(*state.renderer, app, &androidNewFrame);
    state.editorFrame.setOverlay(&androidOverlay);

    app.setLoadingPump([](bool render) {
        if (render && state.editorCreated && state.windowReady && !state.shouldClose)
            renderFrameReal(true);
    });

    if (!state.editorCreated){
        setEditorHost(&app);
        app.initializeSettings();
        ImGui_ImplAndroid_Init(state.window);
        app.setup();
        ImGui::GetIO().ConfigFlags &= ~ImGuiConfigFlags_ViewportsEnable;

        mcp::mcpLaunchOptions().httpPort = mcp::McpServer::DEFAULT_HTTP_PORT;
        app.engineInit(0, nullptr);
        app.engineViewLoaded();
        state.editorCreated = true;
        app.loadStartupProject();
    }else{
        ImGui_ImplAndroid_Init(state.window);
        app.engineViewLoaded();
    }

    app.setWakeCallback([]() {});
    logInfo("Android editor ready");
}

void destroyRenderer(bool viewLost){
    if (state.renderer){
        state.renderer->shutdownImGui();
        state.renderer.reset();
    }
    if (state.editorCreated && viewLost){
        ImGui_ImplAndroid_Shutdown();
        Backend::getApp().engineViewDestroyed();
    }
}

void handleCommand(struct android_app* app, int32_t command){
    switch (command){
        case APP_CMD_INIT_WINDOW:
            if (!app->window) break;
            if (!createEglSurface(app)) break;
            if (!state.renderer){
                createRendererAndStart();
            }else{
                Backend::getApp().engineViewLoaded();
            }
            break;
        case APP_CMD_TERM_WINDOW:
            cancelAllTouches();
            setSoftKeyboard(false);
            touch.keyboardShown = false;
            destroyRenderer(true);
            destroyEglSurface();
            break;
        case APP_CMD_GAINED_FOCUS:
            break;
        case APP_CMD_LOST_FOCUS:
            break;
        case APP_CMD_DESTROY:
            state.shouldClose = true;
            break;
        default:
            break;
    }
}

int32_t handleInput(struct android_app* app, AInputEvent* event){
    if (!state.editorCreated) return 0;
    if (AInputEvent_getType(event) != AINPUT_EVENT_TYPE_MOTION)
        return ImGui_ImplAndroid_HandleInputEvent(event);

    int32_t action = AMotionEvent_getAction(event);
    const int32_t pointerIndex = (action & AMOTION_EVENT_ACTION_POINTER_INDEX_MASK) >> AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;
    action &= AMOTION_EVENT_ACTION_MASK;

    if (action == AMOTION_EVENT_ACTION_DOWN || action == AMOTION_EVENT_ACTION_POINTER_DOWN){
        const int32_t id = AMotionEvent_getPointerId(event, pointerIndex);
        const float x = AMotionEvent_getX(event, pointerIndex);
        const float y = AMotionEvent_getY(event, pointerIndex);
        if (inJoystickZone(x, y)){
            TouchPoint* p = addTouch(id, x, y, TouchPoint::Mode::Joystick);
            if (p) updateJoystick(*p);
            return 1;
        }
        if (inCameraZone(x, y)){
            addTouch(id, x, y, TouchPoint::Mode::Camera);
            return 1;
        }
        return ImGui_ImplAndroid_HandleInputEvent(event);
    }

    if (action == AMOTION_EVENT_ACTION_MOVE){
        const size_t count = AMotionEvent_getPointerCount(event);
        bool handled = false;
        for (size_t i = 0; i < count; i++){
            const int32_t id = AMotionEvent_getPointerId(event, i);
            TouchPoint* p = findTouch(id);
            if (!p) continue;
            handled = true;
            p->x = AMotionEvent_getX(event, i);
            p->y = AMotionEvent_getY(event, i);
            if (p->mode == TouchPoint::Mode::Joystick){
                updateJoystick(*p);
            }else if (!p->cameraDragging){
                const float dx = p->x - p->startX;
                const float dy = p->y - p->startY;
                if (dx * dx + dy * dy > 144.0f) beginCameraDrag(*p);
            }else{
                ImGuiIO& io = ImGui::GetIO();
                io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
                io.AddMousePosEvent(p->x, p->y);
            }
        }
        if (handled) return 1;
        return ImGui_ImplAndroid_HandleInputEvent(event);
    }

    if (action == AMOTION_EVENT_ACTION_UP || action == AMOTION_EVENT_ACTION_POINTER_UP){
        const int32_t id = AMotionEvent_getPointerId(event, pointerIndex);
        TouchPoint* p = findTouch(id);
        if (p){
            p->x = AMotionEvent_getX(event, pointerIndex);
            p->y = AMotionEvent_getY(event, pointerIndex);
            if (p->mode == TouchPoint::Mode::Joystick){
                setJoystickKeys(false, false);
            }else if (p->cameraDragging){
                endCameraDrag(*p);
            }else{
                queueClick(*p);
            }
            removeTouch(id);
            return 1;
        }
        return ImGui_ImplAndroid_HandleInputEvent(event);
    }

    if (action == AMOTION_EVENT_ACTION_CANCEL){
        cancelAllTouches();
        return 1;
    }
    return ImGui_ImplAndroid_HandleInputEvent(event);
}

} // namespace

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

namespace jasperengine::editor{

void runAndroidEditor(struct android_app* app){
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

    const char* dataPath = app->activity ? app->activity->internalDataPath : nullptr;
    if (dataPath && *dataPath){
        setenv("HOME", dataPath, 1);
        setenv("XDG_CONFIG_HOME", dataPath, 1);
        chdir(dataPath);
    }

    while (!state.shouldClose && app->destroyRequested == 0){
        int events = 0;
        struct android_poll_source* source = nullptr;
        while (ALooper_pollOnce(state.editorCreated && state.windowReady ? 0 : -1, nullptr, &events, reinterpret_cast<void**>(&source)) >= 0){
            if (source) source->process(app, source);
            if (app->destroyRequested != 0 || state.shouldClose) break;
        }
        if (state.shouldClose || app->destroyRequested != 0) break;
        if (state.editorCreated && state.windowReady && state.renderer){
            App& editorApp = Backend::getApp();
            editorApp.beforeFrame();
            if (state.shouldClose) break;
            renderFrameReal(false);
            if (editorApp.consumeBenchmarkExit()) state.shouldClose = true;
        }
    }

    if (state.editorCreated){
        App& editorApp = Backend::getApp();
        editorApp.shutdownBackgroundWork();
        editorApp.engineViewDestroyed();
        destroyRenderer(false);
        ImGui_ImplAndroid_Shutdown();
        ImGui::DestroyContext();
        editorApp.engineShutdown();
    }
    setSoftKeyboard(false);
    if (state.jniAttached && app->activity && app->activity->vm){
        app->activity->vm->DetachCurrentThread();
        state.jniAttached = false;
    }
    state.jniEnv = nullptr;
    destroyEglSurface();
}

} // namespace jasperengine::editor

// The real Backend methods used by the shared editor code. The desktop backends define
// their own in BackendLinux.cpp / BackendWin.cpp / BackendMac.mm.
namespace jasperengine::editor{

App Backend::app;

int Backend::init(int, char**){
    return -1;
}

App& Backend::getApp(){
    return app;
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
