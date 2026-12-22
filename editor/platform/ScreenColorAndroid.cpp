// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "platform/ScreenColor.h"

namespace jasperengine::editor::screencolor {

bool liveSupported() { return false; }
bool begin(std::string& why) { why = "Screen colour sampling is not available on Android"; return false; }
void end() {}
bool active() { return false; }
bool cursor(int&, int&) { return false; }
bool read9x9(int, int, uint8_t*) { return false; }
Button pollButton() { return Button::Idle; }
bool toWindow(void*, int, int, float&, float&) { return false; }
bool pickOnceSupported() { return false; }
void pickOnce(std::function<void(bool, float, float, float)> done) { if (done) done(false, 0.0f, 0.0f, 0.0f); }
bool waylandSession() { return false; }

}
