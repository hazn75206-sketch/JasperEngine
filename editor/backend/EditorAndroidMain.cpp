// (c) JasperEngine contributors
// SPDX-License-Identifier: MIT

#include <android_native_app_glue.h>

namespace jasperengine::editor{
    void runAndroidEditor(struct android_app* app);
}

extern "C" void android_main(struct android_app* app){
    jasperengine::editor::runAndroidEditor(app);
}
