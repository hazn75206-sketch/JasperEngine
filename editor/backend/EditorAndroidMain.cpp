// (c) JasperEngine contributors
// SPDX-License-Identifier: MIT

#include <android/log.h>
#include <android_native_app_glue.h>
#include <exception>

namespace jasperengine::editor{
    void runAndroidEditor(struct android_app* app);
}

extern "C" void android_main(struct android_app* app){
    __android_log_print(ANDROID_LOG_INFO, "JasperEditor", "android_main entry");
    try{
        jasperengine::editor::runAndroidEditor(app);
    }catch (const std::exception& e){
        __android_log_print(ANDROID_LOG_ERROR, "JasperEditor", "android_main uncaught exception: %s", e.what());
    }catch (...){
        __android_log_print(ANDROID_LOG_ERROR, "JasperEditor", "android_main uncaught unknown exception");
    }
    __android_log_print(ANDROID_LOG_INFO, "JasperEditor", "android_main exit");
}
