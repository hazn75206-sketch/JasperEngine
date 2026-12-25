// (c) JasperEngine contributors
// SPDX-License-Identifier: MIT

#pragma once

namespace jasperengine::editor::mcp {

#ifdef __ANDROID__
    // Android foreground notification for the running HTTP MCP server (McpServerService.java).
    void androidMcpNotificationOn(int port);
    void androidMcpNotificationOff();
#else
    inline void androidMcpNotificationOn(int) {}
    inline void androidMcpNotificationOff() {}
#endif

} // namespace jasperengine::editor::mcp
