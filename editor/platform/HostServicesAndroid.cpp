// (c) JasperEngine contributors
// SPDX-License-Identifier: MIT
//
// HostServices for the Android editor. The runtime engine answers these through
// its Java bridge; the editor is a NativeActivity, so it supplies its own small
// implementation instead of linking the desktop X11/macOS/Windows providers.

#include "HostServices.h"

#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

namespace jasperengine::HostServices {

bool openURL(const std::string&){
    return false;
}

std::vector<std::string> preferredLocales(){
    return {};
}

std::string regionOverride(){
    return "";
}

std::string operatingSystem(){
    return "Android";
}

std::string operatingSystemVersion(){
#ifdef __ANDROID_API__
    return std::to_string(__ANDROID_API__);
#else
    return "";
#endif
}

std::string deviceModel(){
    return "Android";
}

int systemMemoryMiB(){
    std::ifstream meminfo("/proc/meminfo");
    std::string key;
    long long kilobytes = 0;
    std::string unit;
    while (meminfo >> key){
        if (key == "MemTotal:"){
            meminfo >> kilobytes >> unit;
            break;
        }
        std::string rest;
        std::getline(meminfo, rest);
    }
    return kilobytes > 0 ? static_cast<int>(kilobytes / 1024) : 0;
}

NetworkReachability internetReachability(){
    return NetworkReachability::ReachableViaLocalAreaNetwork;
}

float screenDpi(){
    return 0.0f;
}

float refreshRate(){
    return 60.0f;
}

void setKeepScreenOn(bool){
}

}
