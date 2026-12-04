#pragma once

#include "rad/session.h"

bool rad_read_state(const char *text, RadState *state);
bool rad_read_location(const char *text, RadState *state);
bool rad_read_value(const char *text, RadValue *value);
bool rad_read_list(const char *text, RadListKind kind, size_t offset, size_t limit, RadList *list);
char *rad_take_reply(char **cursor, const char *kind);
