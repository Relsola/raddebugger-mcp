#pragma once

#include "rad/session.h"

typedef struct {
    RadSession rad;
    const char *protocol_version;
    bool ready;
} McpServer;

bool mcp_request(McpServer *server, const char *message, size_t length);
bool mcp_oversized_request(void);
