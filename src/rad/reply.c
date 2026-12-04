#include "rad/reply.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *text;
    size_t length;
} Slice;

static Slice take_line(const char **cursor)
{
    const char *start = *cursor;
    const char *end = strchr(start, '\n');
    *cursor = end ? end + 1 : start + strlen(start);
    if (!end) {
        end = *cursor;
    }
    if (end > start && end[-1] == '\r') {
        --end;
    }
    return (Slice){start, (size_t)(end - start)};
}

static Slice line_field(Slice line, const char *key, size_t indent)
{
    size_t key_length = strlen(key);
    if (line.length <= indent + key_length || strspn(line.text, " ") != indent ||
        memcmp(line.text + indent, key, key_length) || line.text[indent + key_length] != ':') {
        return (Slice){0};
    }
    const char *value = line.text + indent + key_length + 1;
    const char *end = line.text + line.length;
    while (value < end && *value == ' ') {
        ++value;
    }
    return (Slice){value, (size_t)(end - value)};
}

static Slice field(const char *text, const char *key, size_t indent)
{
    for (const char *scan = text; *scan;) {
        Slice value = line_field(take_line(&scan), key, indent);
        if (value.text) {
            return value;
        }
    }
    return (Slice){0};
}

static bool number(Slice value, uint64_t *out)
{
    if (!value.text || !value.length || value.text[0] < '0' || value.text[0] > '9') {
        return false;
    }
    char *end = nullptr;
    *out = strtoull(value.text, &end, 0);
    return end == value.text + value.length;
}

static bool quoted(Slice value, char *out, size_t capacity, bool escaped)
{
    if (value.length < 2 || value.text[0] != '"' || value.text[value.length - 1] != '"') {
        return false;
    }
    size_t size = 0;
    for (size_t i = 1; i < value.length - 1; ++i) {
        char next = value.text[i];
        if (escaped && next == '\\' && i + 1 < value.length - 1) {
            next = value.text[++i];
            switch (next) {
            case 'a': next = '\a'; break;
            case 'b': next = '\b'; break;
            case 'f': next = '\f'; break;
            case 'n': next = '\n'; break;
            case 'r': next = '\r'; break;
            case 't': next = '\t'; break;
            case 'v': next = '\v'; break;
            }
        }
        if (size + 1 >= capacity) {
            out[0] = '\0';
            return false;
        }
        out[size++] = next;
    }
    out[size] = '\0';
    return true;
}

static bool section(const char *text, const char *key, RadState *state, bool locals)
{
    Slice header = field(text, key, 1);
    if (!header.text) {
        return false;
    }
    const char *scan = strchr(header.text, '\n');
    if (!scan) {
        return false;
    }
    for (++scan; *scan;) {
        Slice line = take_line(&scan);
        if (line.length == 2 && !memcmp(line.text, " }", 2)) {
            return true;
        }
        if (!locals) {
            state->threads += line.length == 3 && !memcmp(line.text, "  {", 3);
            continue;
        }
        if (line.length <= 1 || line.text[1] == '{') {
            continue;
        }
        if (state->local_count == RAD_LOCALS_CAP || line.length > RAD_LOCAL_NAME_CAP) {
            state->locals_truncated = true;
            continue;
        }
        char *name = state->locals[state->local_count++];
        memcpy(name, line.text + 1, line.length - 1);
        name[line.length - 1] = '\0';
    }
    return false;
}

bool rad_read_state(const char *text, RadState *state)
{
    *state = (RadState){0};
    uint64_t running = 0;
    if (strncmp(text, "state:", 6) ||
        !number(field(text, "running", 1), &running) ||
        !number(field(text, "run_gen", 1), &state->run_gen) ||
        !number(field(text, "stop_count", 1), &state->stop_count) ||
        !section(text, "threads", state, false) || !section(text, "locals", state, true)) {
        return false;
    }
    state->running = running != 0;
    number(field(text, "ip", 1), &state->ip);
    number(field(text, "line_num", 3), &state->line);
    quoted(field(text, "file_name", 3), state->file, sizeof(state->file), false);
    quoted(field(text, "version", 1), state->version, sizeof(state->version), true);
    quoted(field(text, "ip_voff_symbol", 1), state->function, sizeof(state->function), true);
    quoted(field(text, "explanation", 2), state->reason, sizeof(state->reason), true);
    return true;
}

bool rad_read_location(const char *text, RadState *state)
{
    char file[WIN_PATH_CAP];
    uint64_t line;
    if (strncmp(text, "lines:", 6) ||
        !quoted(field(text, "file_path", 2), file, sizeof(file), false) ||
        !number(field(text, "line_num", 2), &line)) {
        return false;
    }
    memcpy(state->file, file, strlen(file) + 1);
    state->line = line;
    return true;
}

bool rad_read_value(const char *text, RadValue *value)
{
    Slice status = field(text, "memory_status", 1);
    value->memory_status = RAD_MEMORY_UNKNOWN;
    if (status.text) {
        char name[16];
        if (!quoted(status, name, sizeof(name), false)) {
            return false;
        }
        if (!strcmp(name, "ready")) {
            value->memory_status = RAD_MEMORY_READY;
        } else if (!strcmp(name, "pending")) {
            value->memory_status = RAD_MEMORY_PENDING;
        } else if (!strcmp(name, "unreadable")) {
            value->memory_status = RAD_MEMORY_UNREADABLE;
        } else {
            return false;
        }
    }
    return !strncmp(text, "eval:", 5) &&
           quoted(field(text, "value", 1), value->value, sizeof(value->value), true) &&
           quoted(field(text, "type", 1), value->type, sizeof(value->type), true) &&
           quoted(field(text, "msgs", 1), value->diagnostics, sizeof(value->diagnostics), true);
}

static bool line_is(Slice line, const char *text)
{
    size_t length = strlen(text);
    return line.length == length && !memcmp(line.text, text, length);
}

static bool address_range(Slice range, uint64_t *start, uint64_t *end)
{
    if (range.length < 6 || range.text[0] != '[' || range.text[range.length - 1] != ')') {
        return false;
    }
    const char *comma = memchr(range.text, ',', range.length);
    if (!comma || comma + 2 >= range.text + range.length || comma[1] != ' ') {
        return false;
    }
    return number((Slice){range.text + 1, (size_t)(comma - range.text - 1)}, start) &&
           number((Slice){comma + 2, (size_t)(range.text + range.length - comma - 3)}, end);
}

static bool read_entity(const char **cursor, RadListKind kind, RadItem *item)
{
    Slice name = {0}, id = {0}, ip = {0}, range = {0};
    while (**cursor) {
        Slice line = take_line(cursor);
        if (line_is(line, "  }")) {
            if (!quoted(name, item->name, sizeof(item->name), true)) {
                return false;
            }
            return kind == RAD_THREADS ? number(id, &item->id) && number(ip, &item->address)
                                       : address_range(range, &item->address, &item->end_address);
        }
        Slice value = line_field(line, "name", 3);
        if (value.text) {
            name = value;
        }
        value = line_field(line, "id", 3);
        if (value.text) {
            id = value;
        }
        value = line_field(line, "ip", 3);
        if (value.text) {
            ip = value;
        }
        value = line_field(line, "vaddr_range", 3);
        if (value.text) {
            range = value;
        }
    }
    return false;
}

static bool read_breakpoint(Slice line, RadItem *item)
{
    const char *file_prefix = "  {file: ";
    const char *address_prefix = "  {address: ";
    size_t prefix = strlen(file_prefix);
    if (line.length > prefix && !memcmp(line.text, file_prefix, prefix)) {
        item->is_expression = false;
    } else {
        prefix = strlen(address_prefix);
        if (line.length <= prefix || memcmp(line.text, address_prefix, prefix)) {
            return false;
        }
        item->is_expression = true;
    }
    if (line.text[prefix] != '"' || line.text[line.length - 1] != '}') {
        return false;
    }

    size_t end = prefix + 1;
    while (end < line.length && line.text[end] != '"') {
        end += line.text[end] == '\\' ? 2 : 1;
    }
    if (end >= line.length ||
        !quoted((Slice){line.text + prefix, end - prefix + 1}, item->name, sizeof(item->name), true)) {
        return false;
    }
    if (item->is_expression) {
        return end + 2 == line.length;
    }
    const char suffix[] = ", line: ";
    size_t start = end + sizeof(suffix);
    return start < line.length && !memcmp(line.text + end + 1, suffix, sizeof(suffix) - 1) &&
           number((Slice){line.text + start, line.length - start - 1}, &item->line);
}

bool rad_read_list(const char *text, RadListKind kind, size_t offset, size_t limit, RadList *list)
{
    static const char *const names[] = {"threads", "modules", "breakpoints"};
    list->count = 0;
    list->total = 0;
    if (strncmp(text, "state:", 6)) {
        return false;
    }
    Slice header = field(text, names[kind], 1);
    const char *scan = header.text ? strchr(header.text, '\n') : nullptr;
    if (!scan) {
        return false;
    }
    ++scan;
    if (!line_is(take_line(&scan), " {")) {
        return false;
    }

    while (*scan) {
        Slice line = take_line(&scan);
        if (line_is(line, " }")) {
            return true;
        }
        RadItem item = {0};
        bool valid = kind == RAD_BREAKPOINTS ? read_breakpoint(line, &item) :
                    line_is(line, "  {") && read_entity(&scan, kind, &item);
        if (!valid) {
            return false;
        }
        if (list->total >= offset && list->count < limit) {
            list->items[list->count++] = item;
        }
        ++list->total;
    }
    return false;
}

char *rad_take_reply(char **cursor, const char *kind)
{
    char *reply = *cursor;
    size_t length = strlen(kind);
    if (strncmp(reply, kind, length) || reply[length] != ':') {
        return nullptr;
    }
    char *end = strstr(reply, "\n}");
    if (!end) {
        return nullptr;
    }
    end += 2;
    char *next = end;
    if (*next == '\r') {
        ++next;
    }
    if (*next == '\n') {
        ++next;
    } else if (*next) {
        return nullptr;
    }
    *end = '\0';
    *cursor = next;
    return reply;
}
