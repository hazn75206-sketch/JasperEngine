// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

namespace jasperengine::editor::cpp_support {

#if defined(__ANDROID__)
    inline constexpr bool kSupported = false;
#else
    inline constexpr bool kSupported = true;
#endif

    inline constexpr const char* kUnsupportedMessage =
        "C++ is not supported on Android/mobile platforms. Use Lua scripts to play.";
}

