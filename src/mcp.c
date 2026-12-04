#include "mcp.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "yyjson.h"

#define LIST_COUNT(list) (sizeof(list) / sizeof((list)[0]))
#define PROTOCOL_VERSION "2025-11-25"
#define SERVER_VERSION "0.3.2"

typedef enum {
    PARAM_STRING, PARAM_UINT, PARAM_BOOL, PARAM_ARGUMENTS, PARAM_ACTION, PARAM_SECTION,
} Kind;

typedef struct {
    const char *name;
    Kind kind;
    bool required;
    unsigned minimum;
    unsigned maximum;
} Parameter;

typedef enum {
    LAUNCH, CONNECT, STATE, SET_BREAKPOINT, REMOVE_BREAKPOINT, RUN, EVAL, UI, CLOSE,
    LIST, STACK, EVAL_MANY, SELECT_FRAME,
} Operation;

typedef struct {
    const char *name;
    const char *description;
    Operation operation;
    const Parameter *parameters;
    size_t count;
} Tool;

static const char *const actions[] = {
    "continue", "step_into", "step_over", "step_out", "pause",
    "run_to_line", "step_into_inst", "step_over_inst", "restart",
};
static const char *const sections[] = {"threads", "modules", "breakpoints"};
static_assert(LIST_COUNT(actions) == RAD_RESTART + 1);
static_assert(LIST_COUNT(sections) == RAD_BREAKPOINTS + 1);

static const Parameter launch_params[] = {
    {"program", PARAM_STRING, true, 1, WIN_PATH_CAP - 1},
    {"args", PARAM_ARGUMENTS, false, 0, 32},
    {"cwd", PARAM_STRING, false, 1, WIN_PATH_CAP - 1},
    {"stdin_file", PARAM_STRING, false, 1, WIN_PATH_CAP - 1},
    {"visible", PARAM_BOOL, false, 0, 0},
};
static const Parameter connect_params[] = {
    {"port", PARAM_UINT, false, 1, UINT16_MAX},
    {"control", PARAM_BOOL, false, 0, 0},
};
static const Parameter breakpoint_params[] = {
    {"file", PARAM_STRING, false, 1, WIN_PATH_CAP - 1},
    {"line", PARAM_UINT, false, 1, INT32_MAX},
    {"address", PARAM_STRING, false, 3, 18},
};
static const Parameter remove_params[] = {{"id", PARAM_STRING, true, 2, 17}};
static const Parameter run_params[] = {
    {"action", PARAM_ACTION, true, 0, 0},
    {"file", PARAM_STRING, false, 1, WIN_PATH_CAP - 1},
    {"line", PARAM_UINT, false, 1, INT32_MAX},
    {"wait_ms", PARAM_UINT, false, 50, 10000},
};
static const Parameter eval_params[] = {
    {"expression", PARAM_STRING, true, 1, 1024},
    {"stop_id", PARAM_STRING, false, 1, RAD_STOP_ID_CAP - 1},
};
static const Parameter list_params[] = {
    {"section", PARAM_SECTION, true, 0, 0},
    {"offset", PARAM_UINT, false, 0, 100000},
    {"limit", PARAM_UINT, false, 1, RAD_LIST_CAP},
};
static const Parameter stack_params[] = {
    {"thread_index", PARAM_UINT, false, 0, UINT16_MAX},
    {"offset", PARAM_UINT, false, 0, 4096},
    {"limit", PARAM_UINT, false, 1, RAD_STACK_CAP},
    {"stop_id", PARAM_STRING, false, 1, RAD_STOP_ID_CAP - 1},
};
static const Parameter eval_many_params[] = {
    {"expressions", PARAM_ARGUMENTS, true, 1, RAD_EVAL_CAP},
    {"stop_id", PARAM_STRING, false, 1, RAD_STOP_ID_CAP - 1},
    {"resample", PARAM_BOOL, false, 0, 0},
};
static const Parameter select_frame_params[] = {
    {"unwind_count", PARAM_UINT, true, 0, UINT16_MAX},
    {"expected_address", PARAM_STRING, false, 3, 18},
    {"stop_id", PARAM_STRING, false, 1, RAD_STOP_ID_CAP - 1},
};
static const Parameter ui_params[] = {{"visible", PARAM_BOOL, true, 0, 0}};

static const Tool tools[] = {
    {"debug_launch", "Start a local program in a dedicated RAD instance and stop at entry. Use an absolute executable path. The optional stdin_file supplies input.", LAUNCH,
     launch_params, LIST_COUNT(launch_params)},
    {"debug_connect", "Observe an existing local RAD IPC endpoint (port 7423 by default). Set control only when taking over execution or UI.", CONNECT,
     connect_params, LIST_COUNT(connect_params)},
    {"debug_state", "Read the current stop location, reason and local variable names.", STATE, nullptr, 0},
    {"debug_set_breakpoint", "Add a breakpoint by file and 1-based line, or by hexadecimal address. Returns a removable ID.", SET_BREAKPOINT,
     breakpoint_params, LIST_COUNT(breakpoint_params)},
    {"debug_remove_breakpoint", "Remove a breakpoint by the ID returned when it was added.", REMOVE_BREAKPOINT,
     remove_params, LIST_COUNT(remove_params)},
    {"debug_run", "Control execution. run_to_line requires file and line. restart requires a managed session. Default wait_ms is 4000.", RUN,
     run_params, LIST_COUNT(run_params)},
    {"debug_eval", "Read one RAD expression in the selected stopped context. Pass stop_id from state to detect a stale stop.", EVAL,
     eval_params, LIST_COUNT(eval_params)},
    {"debug_list", "Page through threads, modules or breakpoints. Thread indexes can be used with debug_stack.", LIST,
     list_params, LIST_COUNT(list_params)},
    {"debug_stack", "Page through a stopped call stack. Omit thread_index for the selected thread. Frame indexes can include inlined frames.", STACK,
     stack_params, LIST_COUNT(stack_params)},
    {"debug_eval_many", "Evaluate 1–8 expressions in input order. Pass stop_id from state. Retries pending memory when RAD reports it. Set resample to compare two samples.", EVAL_MANY,
     eval_many_params, LIST_COUNT(eval_many_params)},
    {"debug_select_frame", "Request a physical unwind frame on RAD's selected thread and report the observed address. Pass expected_address to verify the frame.", SELECT_FRAME,
     select_frame_params, LIST_COUNT(select_frame_params)},
    {"debug_ui", "Show or hide the same RAD session window.", UI, ui_params, LIST_COUNT(ui_params)},
    {"debug_close", "Close a managed RAD session, or release a connection to an existing instance.", CLOSE, nullptr, 0},
};

static const char *string_value(yyjson_val *value)
{
    const char *text = yyjson_get_str(value);
    return text && strlen(text) == yyjson_get_len(value) ? text : nullptr;
}

static const char *arg_string(yyjson_val *args, const char *key)
{
    return string_value(yyjson_obj_get(args, key));
}

static uint64_t arg_uint(yyjson_val *args, const char *key, uint64_t default_value)
{
    yyjson_val *value = yyjson_obj_get(args, key);
    return value ? yyjson_get_uint(value) : default_value;
}

static bool arg_bool(yyjson_val *args, const char *key)
{
    return yyjson_get_bool(yyjson_obj_get(args, key));
}

static int enum_value(const char *const *choices, size_t count, const char *text)
{
    for (size_t i = 0; text && i < count; ++i) {
        if (!strcmp(choices[i], text)) {
            return (int)i;
        }
    }
    return -1;
}

static bool plain_string(yyjson_val *value, size_t minimum, size_t maximum)
{
    const char *text = string_value(value);
    size_t length = yyjson_get_len(value);
    if (!text || length < minimum || length > maximum) {
        return false;
    }
    for (const unsigned char *p = (const unsigned char *)text; *p; ++p) {
        if (*p < 32 || *p == 127) {
            return false;
        }
    }
    return true;
}

static bool valid_value(const Parameter *parameter, yyjson_val *value)
{
    switch (parameter->kind) {
    case PARAM_STRING:
        return plain_string(value, parameter->minimum, parameter->maximum);
    case PARAM_UINT:
        return yyjson_is_uint(value) && yyjson_get_uint(value) >= parameter->minimum &&
               yyjson_get_uint(value) <= parameter->maximum;
    case PARAM_BOOL:
        return yyjson_is_bool(value);
    case PARAM_ACTION:
        return enum_value(actions, LIST_COUNT(actions), string_value(value)) >= 0;
    case PARAM_SECTION:
        return enum_value(sections, LIST_COUNT(sections), string_value(value)) >= 0;
    case PARAM_ARGUMENTS: {
        if (!yyjson_is_arr(value) || yyjson_arr_size(value) < parameter->minimum ||
            yyjson_arr_size(value) > parameter->maximum) {
            return false;
        }
        yyjson_arr_iter iter = yyjson_arr_iter_with(value);
        yyjson_val *item;
        while ((item = yyjson_arr_iter_next(&iter))) {
            if (!plain_string(item, 0, 2048)) {
                return false;
            }
        }
        return true;
    }
    }
    return false;
}

static bool validate(const Tool *tool, yyjson_val *args, RadError *error)
{
    if (args && !yyjson_is_obj(args)) {
        return rad_error(error, "invalid_arguments", "Tool arguments must be an object.");
    }
    uint32_t seen = 0;
    yyjson_obj_iter iter = yyjson_obj_iter_with(args);
    yyjson_val *key;
    while ((key = yyjson_obj_iter_next(&iter))) {
        const char *name = string_value(key);
        size_t i = 0;
        while (name && i < tool->count && strcmp(name, tool->parameters[i].name)) {
            ++i;
        }
        if (!name || i == tool->count || (seen & (1u << i))) {
            return rad_error(error, "invalid_arguments", "Unknown or duplicate tool argument.");
        }
        seen |= 1u << i;
        if (!valid_value(&tool->parameters[i], yyjson_obj_iter_get_val(key))) {
            rad_error(error, "invalid_arguments", "");
            snprintf(error->message, sizeof(error->message), "Invalid value for %s.", name);
            return false;
        }
    }
    for (size_t i = 0; i < tool->count; ++i) {
        if (tool->parameters[i].required && !(seen & (1u << i))) {
            rad_error(error, "invalid_arguments", "");
            snprintf(error->message, sizeof(error->message), "Missing argument %s.", tool->parameters[i].name);
            return false;
        }
    }
    return true;
}

static yyjson_mut_val *schema(yyjson_mut_doc *doc, const Tool *tool)
{
    static const char *const types[] = {"string", "integer", "boolean", "array", "string", "string"};
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, root, "type", "object");
    yyjson_mut_obj_add_bool(doc, root, "additionalProperties", false);
    yyjson_mut_val *properties = yyjson_mut_obj_add_obj(doc, root, "properties");
    yyjson_mut_val *required = yyjson_mut_obj_add_arr(doc, root, "required");
    for (size_t i = 0; i < tool->count; ++i) {
        const Parameter *param = &tool->parameters[i];
        yyjson_mut_val *property = yyjson_mut_obj_add_obj(doc, properties, param->name);
        yyjson_mut_obj_add_str(doc, property, "type", types[param->kind]);
        if (param->required) {
            yyjson_mut_arr_add_str(doc, required, param->name);
        }
        switch (param->kind) {
        case PARAM_STRING:
            yyjson_mut_obj_add_uint(doc, property, "minLength", param->minimum);
            yyjson_mut_obj_add_uint(doc, property, "maxLength", param->maximum);
            break;
        case PARAM_UINT:
            yyjson_mut_obj_add_uint(doc, property, "minimum", param->minimum);
            yyjson_mut_obj_add_uint(doc, property, "maximum", param->maximum);
            break;
        case PARAM_ARGUMENTS:
            if (param->minimum) {
                yyjson_mut_obj_add_uint(doc, property, "minItems", param->minimum);
            }
            yyjson_mut_obj_add_uint(doc, property, "maxItems", param->maximum);
            yyjson_mut_obj_add_str(doc, yyjson_mut_obj_add_obj(doc, property, "items"), "type", "string");
            break;
        case PARAM_ACTION:
        case PARAM_SECTION: {
            const char *const *names = param->kind == PARAM_ACTION ? actions : sections;
            size_t count = param->kind == PARAM_ACTION ? LIST_COUNT(actions) : LIST_COUNT(sections);
            yyjson_mut_val *choices = yyjson_mut_obj_add_arr(doc, property, "enum");
            for (size_t j = 0; j < count; ++j) {
                yyjson_mut_arr_add_str(doc, choices, names[j]);
            }
        } break;
        case PARAM_BOOL:
            break;
        }
    }
    return root;
}

static yyjson_mut_val *list_tools(yyjson_mut_doc *doc)
{
    yyjson_mut_val *result = yyjson_mut_obj(doc);
    yyjson_mut_val *entries = yyjson_mut_obj_add_arr(doc, result, "tools");
    for (size_t i = 0; i < LIST_COUNT(tools); ++i) {
        const Tool *tool = &tools[i];
        yyjson_mut_val *entry = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_str(doc, entry, "name", tool->name);
        yyjson_mut_obj_add_str(doc, entry, "description", tool->description);
        yyjson_mut_obj_add_val(doc, entry, "inputSchema", schema(doc, tool));
        yyjson_mut_arr_append(entries, entry);
    }
    return result;
}

static void add_state(yyjson_mut_doc *doc, yyjson_mut_val *result, const RadSession *rad,
                      const RadState *state)
{
    char address[40];
    snprintf(address, sizeof(address), "127.0.0.1:%u", (unsigned)rad->port);
    yyjson_mut_obj_add_strcpy(doc, result, "ipc_addr", address);
    yyjson_mut_obj_add_uint(doc, result, "debugger_pid", rad->process.pid);
    yyjson_mut_obj_add_str(doc, result, "ownership", rad->process.job ? "managed" : "connected");
    yyjson_mut_obj_add_bool(doc, result, "control", rad->control);
    yyjson_mut_obj_add_strcpy(doc, result, "rad_version", state->version);
    yyjson_mut_obj_add_uint(doc, result, "stop_count", state->stop_count);
    yyjson_mut_obj_add_uint(doc, result, "thread_count", state->threads);
    if (state->timed_out) {
        yyjson_mut_obj_add_bool(doc, result, "timed_out", true);
    }
    const char *phase = "idle";
    if (state->running) {
        phase = "running";
    } else if (rad_paused(state)) {
        phase = "stopped";
        char stop[RAD_STOP_ID_CAP];
        rad_stop_id(rad, state, stop);
        yyjson_mut_obj_add_strcpy(doc, result, "stop_id", stop);
        yyjson_mut_obj_add_strcpy(doc, result, "reason", state->reason);
        if (state->function[0]) {
            yyjson_mut_obj_add_strcpy(doc, result, "function", state->function);
        }
        if (state->file[0] && state->line) {
            yyjson_mut_val *source = yyjson_mut_obj_add_obj(doc, result, "source");
            yyjson_mut_obj_add_strcpy(doc, source, "file", state->file);
            yyjson_mut_obj_add_uint(doc, source, "line", state->line);
        }
        yyjson_mut_val *names = yyjson_mut_obj_add_arr(doc, result, "locals");
        for (size_t i = 0; i < state->local_count; ++i) {
            yyjson_mut_arr_add_strcpy(doc, names, state->locals[i]);
        }
        if (state->locals_truncated) {
            yyjson_mut_obj_add_bool(doc, result, "locals_truncated", true);
        }
    } else if (state->stop_count && !state->threads) {
        phase = "exited";
    }
    yyjson_mut_obj_add_str(doc, result, "state", phase);
}

static void add_address(yyjson_mut_doc *doc, yyjson_mut_val *item, const char *key, uint64_t address)
{
    char hex[19];
    snprintf(hex, sizeof(hex), "0x%" PRIx64, address);
    yyjson_mut_obj_add_strcpy(doc, item, key, hex);
}

static bool read_address(yyjson_val *args, const char *key, uint64_t *address, RadError *error)
{
    const char *hex = arg_string(args, key);
    *address = 0;
    if (hex && (strncmp(hex, "0x", 2) || hex[2 + strspn(hex + 2, "0123456789abcdefABCDEF")] ||
                !(*address = strtoull(hex + 2, nullptr, 16)))) {
        error->code = "invalid_arguments";
        snprintf(error->message, sizeof(error->message), "%s must be a nonzero hexadecimal address with a 0x prefix.", key);
        return false;
    }
    return true;
}

static void add_memory_status(yyjson_mut_doc *doc, yyjson_mut_val *item, const RadValue *value)
{
    static const char *const names[] = {nullptr, "ready", "pending", "unreadable"};
    if (value->memory_status != RAD_MEMORY_UNKNOWN) {
        yyjson_mut_obj_add_str(doc, item, "memory_status", names[value->memory_status]);
    }
}

static bool execute(RadSession *rad, Operation op, yyjson_val *args, yyjson_mut_doc *doc,
                    yyjson_mut_val *result, RadError *error)
{
    RadState state;
    switch (op) {
    case LAUNCH: {
        const char *argv[33] = {0};
        yyjson_val *items = yyjson_obj_get(args, "args");
        for (size_t i = 0; i < yyjson_arr_size(items); ++i) {
            argv[i] = yyjson_get_str(yyjson_arr_get(items, i));
        }
        RadLaunch launch = {arg_string(args, "program"), arg_string(args, "cwd"),
                            arg_string(args, "stdin_file"), argv, arg_bool(args, "visible")};
        if (!rad_launch(rad, &launch, &state, error)) {
            return false;
        }
    } break;
    case CONNECT:
        if (!rad_connect(rad, (uint16_t)arg_uint(args, "port", 7423),
                         arg_bool(args, "control"), &state, error)) {
            return false;
        }
        break;
    case STATE:
        if (!rad_state(rad, &state, error)) {
            return false;
        }
        break;
    case RUN: {
        const char *action = arg_string(args, "action");
        if (!rad_run(rad, (RadAction)enum_value(actions, LIST_COUNT(actions), action),
                     arg_string(args, "file"), (uint32_t)arg_uint(args, "line", 0),
                     (DWORD)arg_uint(args, "wait_ms", 4000), &state, error)) {
            return false;
        }
    } break;
    case SET_BREAKPOINT: {
        char id[24];
        uint64_t address;
        if (!read_address(args, "address", &address, error) ||
            !rad_set_breakpoint(rad, arg_string(args, "file"),
                                (uint32_t)arg_uint(args, "line", 0), address,
                                id, error)) {
            return false;
        }
        return yyjson_mut_obj_add_strcpy(doc, result, "breakpoint_id", id);
    }
    case REMOVE_BREAKPOINT:
        return rad_remove_breakpoint(rad, arg_string(args, "id"), error) &&
               yyjson_mut_obj_add_bool(doc, result, "accepted", true);
    case EVAL: {
        RadValue value;
        if (!rad_eval(rad, arg_string(args, "expression"), arg_string(args, "stop_id"), &value, error)) {
            return false;
        }
        yyjson_mut_obj_add_strcpy(doc, result, "value", value.value);
        yyjson_mut_obj_add_strcpy(doc, result, "type", value.type);
        add_memory_status(doc, result, &value);
        return yyjson_mut_obj_add_str(doc, result, "freshness", "rad_cache");
    }
    case LIST: {
        const char *section = arg_string(args, "section");
        RadListKind kind = (RadListKind)enum_value(sections, LIST_COUNT(sections), section);
        size_t offset = (size_t)arg_uint(args, "offset", 0);
        size_t limit = (size_t)arg_uint(args, "limit", 8);
        RadList list;
        if (!rad_list(rad, kind, offset, limit, &list, error)) {
            return false;
        }
        yyjson_mut_obj_add_strcpy(doc, result, "section", section);
        yyjson_mut_obj_add_uint(doc, result, "total", list.total);
        yyjson_mut_val *items = yyjson_mut_obj_add_arr(doc, result, "items");
        for (size_t i = 0; i < list.count; ++i) {
            const RadItem *entry = &list.items[i];
            yyjson_mut_val *item = yyjson_mut_obj(doc);
            yyjson_mut_arr_append(items, item);
            switch (kind) {
            case RAD_THREADS:
                yyjson_mut_obj_add_uint(doc, item, "index", offset + i);
                yyjson_mut_obj_add_uint(doc, item, "id", entry->id);
                yyjson_mut_obj_add_strcpy(doc, item, "name", entry->name);
                add_address(doc, item, "ip", entry->address);
                break;
            case RAD_MODULES:
                yyjson_mut_obj_add_strcpy(doc, item, "path", entry->name);
                add_address(doc, item, "base", entry->address);
                add_address(doc, item, "end", entry->end_address);
                break;
            case RAD_BREAKPOINTS:
                yyjson_mut_obj_add_strcpy(doc, item, entry->is_expression ? "expression" : "file", entry->name);
                if (!entry->is_expression) {
                    yyjson_mut_obj_add_uint(doc, item, "line", entry->line);
                }
                break;
            }
        }
        if (offset + list.count < list.total) {
            yyjson_mut_obj_add_uint(doc, result, "next_offset", offset + list.count);
        }
        return true;
    }
    case STACK: {
        yyjson_val *index = yyjson_obj_get(args, "thread_index");
        int thread_index = index ? (int)yyjson_get_uint(index) : -1;
        size_t offset = (size_t)arg_uint(args, "offset", 0);
        size_t limit = (size_t)arg_uint(args, "limit", 8);
        RadStack stack;
        if (!rad_stack(rad, thread_index, offset, limit, arg_string(args, "stop_id"), &stack, error)) {
            return false;
        }
        yyjson_mut_obj_add_strcpy(doc, result, "stop_id", stack.stop_id);
        if (index) {
            yyjson_mut_obj_add_uint(doc, result, "thread_index", (unsigned)thread_index);
        }
        yyjson_mut_val *frames = yyjson_mut_obj_add_arr(doc, result, "frames");
        for (size_t i = 0; i < stack.count; ++i) {
            yyjson_mut_val *frame = yyjson_mut_obj(doc);
            yyjson_mut_arr_append(frames, frame);
            yyjson_mut_obj_add_uint(doc, frame, "index", offset + i);
            yyjson_mut_obj_add_strcpy(doc, frame, "function", stack.frames[i].function);
            add_address(doc, frame, "address", stack.frames[i].address);
        }
        if (stack.count == limit && offset + limit <= stack_params[1].maximum) {
            yyjson_mut_obj_add_uint(doc, result, "next_offset", offset + limit);
        }
        return true;
    }
    case EVAL_MANY: {
        yyjson_val *items = yyjson_obj_get(args, "expressions");
        size_t count = yyjson_arr_size(items);
        const char *expressions[RAD_EVAL_CAP];
        for (size_t i = 0; i < count; ++i) {
            expressions[i] = yyjson_get_str(yyjson_arr_get(items, i));
        }
        char stop[RAD_STOP_ID_CAP];
        RadValue first[RAD_EVAL_CAP], latest[RAD_EVAL_CAP];
        if (!rad_eval_many(rad, expressions, count, arg_string(args, "stop_id"), first, stop, error)) {
            return false;
        }
        const RadValue *values = first;
        if (arg_bool(args, "resample")) {
            char sampled_stop[RAD_STOP_ID_CAP];
            if (!rad_eval_many(rad, expressions, count, stop, latest, sampled_stop, error)) {
                return false;
            }
            yyjson_mut_val *changed = yyjson_mut_obj_add_arr(doc, result, "changed_indices");
            for (size_t i = 0; i < count; ++i) {
                if (strcmp(first[i].value, latest[i].value) || strcmp(first[i].type, latest[i].type) ||
                    strcmp(first[i].diagnostics, latest[i].diagnostics) ||
                    first[i].memory_status != latest[i].memory_status) {
                    yyjson_mut_arr_add_uint(doc, changed, i);
                }
            }
            values = latest;
        }
        yyjson_mut_obj_add_str(doc, result, "freshness", "rad_cache");
        yyjson_mut_val *results = yyjson_mut_obj_add_arr(doc, result, "values");
        for (size_t i = 0; i < count; ++i) {
            yyjson_mut_val *item = yyjson_mut_obj(doc);
            yyjson_mut_arr_append(results, item);
            add_memory_status(doc, item, &values[i]);
            RadError item_error = {0};
            if (rad_check_value(&values[i], &item_error)) {
                yyjson_mut_obj_add_strcpy(doc, item, "value", values[i].value);
                yyjson_mut_obj_add_strcpy(doc, item, "type", values[i].type);
            } else {
                yyjson_mut_obj_add_str(doc, item, "code", item_error.code);
                yyjson_mut_obj_add_strcpy(doc, item, "message", item_error.message);
            }
        }
        return true;
    }
    case SELECT_FRAME: {
        uint64_t address;
        if (!read_address(args, "expected_address", &address, error)) {
            return false;
        }
        unsigned unwind_count = (unsigned)arg_uint(args, "unwind_count", 0);
        char stop[RAD_STOP_ID_CAP];
        RadFrame frame;
        if (!rad_select_frame(rad, unwind_count, address, arg_string(args, "stop_id"), &frame, stop, error)) {
            return false;
        }
        yyjson_mut_obj_add_uint(doc, result, "requested_unwind_count", unwind_count);
        yyjson_mut_obj_add_strcpy(doc, result, "stop_id", stop);
        yyjson_mut_obj_add_strcpy(doc, result, "function", frame.function);
        add_address(doc, result, "address", frame.address);
        return true;
    }
    case UI: {
        bool visible = arg_bool(args, "visible");
        return rad_ui(rad, visible, error) &&
               yyjson_mut_obj_add_bool(doc, result, "visible_requested", visible);
    }
    case CLOSE:
        rad_close(rad);
        return yyjson_mut_obj_add_bool(doc, result, "closed", true);
    }
    add_state(doc, result, rad, &state);
    return true;
}

static yyjson_mut_val *tool_result(yyjson_mut_doc *doc, yyjson_mut_val *data, bool failed)
{
    yyjson_mut_val *result = yyjson_mut_obj(doc);
    size_t length = 0;
    char *text = yyjson_mut_val_write(data, 0, &length);
    if (!text) {
        return nullptr;
    }
    yyjson_mut_val *content = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, content, "type", "text");
    yyjson_mut_obj_add_strncpy(doc, content, "text", text, length);
    free(text);
    yyjson_mut_val *items = yyjson_mut_obj_add_arr(doc, result, "content");
    yyjson_mut_arr_append(items, content);
    yyjson_mut_obj_add_val(doc, result, "structuredContent", data);
    yyjson_mut_obj_add_bool(doc, result, "isError", failed);
    return result;
}

static yyjson_mut_val *call_tool(McpServer *server, const Tool *tool, yyjson_val *args,
                                 yyjson_mut_doc *doc)
{
    RadError error = {0};
    yyjson_mut_val *data = yyjson_mut_obj(doc);
    bool success = validate(tool, args, &error) &&
                   execute(&server->rad, tool->operation, args, doc, data, &error);
    if (!success) {
        yyjson_mut_obj_add_str(doc, data, "code", error.code ? error.code : "internal_error");
        yyjson_mut_obj_add_strcpy(doc, data, "message", error.message);
    }
    return tool_result(doc, data, !success);
}

static bool write_response(yyjson_mut_doc *doc)
{
    size_t length = 0;
    char *json = yyjson_mut_write(doc, 0, &length);
    if (!json) {
        return false;
    }
    bool ok = fwrite(json, 1, length, stdout) == length &&
              fputc('\n', stdout) != EOF && fflush(stdout) == 0;
    free(json);
    return ok;
}

static yyjson_mut_val *envelope(yyjson_mut_doc *doc, yyjson_val *id)
{
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
    yyjson_mut_obj_add_val(doc, root, "id", id ? yyjson_val_mut_copy(doc, id) : yyjson_mut_null(doc));
    return root;
}

static void rpc_error(yyjson_mut_doc *doc, yyjson_mut_val *root, int code, const char *message)
{
    yyjson_mut_val *error = yyjson_mut_obj_add_obj(doc, root, "error");
    yyjson_mut_obj_add_sint(doc, error, "code", code);
    yyjson_mut_obj_add_str(doc, error, "message", message);
}

static bool invalid_request(int code, const char *message)
{
    yyjson_mut_doc *out = yyjson_mut_doc_new(nullptr);
    rpc_error(out, envelope(out, nullptr), code, message);
    bool ok = write_response(out);
    yyjson_mut_doc_free(out);
    return ok;
}

bool mcp_oversized_request(void)
{
    return invalid_request(-32700, "JSON-RPC message exceeds 64 KiB.");
}

static yyjson_mut_val *initialize(McpServer *server, const char *version, yyjson_mut_doc *doc)
{
    static const char *const versions[] = {PROTOCOL_VERSION, "2025-06-18", "2025-03-26"};
    server->protocol_version = PROTOCOL_VERSION;
    for (size_t i = 0; i < LIST_COUNT(versions); ++i) {
        if (!strcmp(version, versions[i])) {
            server->protocol_version = versions[i];
            break;
        }
    }
    yyjson_mut_val *result = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, result, "protocolVersion", server->protocol_version);
    yyjson_mut_val *capabilities = yyjson_mut_obj_add_obj(doc, result, "capabilities");
    yyjson_mut_obj_add_obj(doc, capabilities, "tools");
    yyjson_mut_val *info = yyjson_mut_obj_add_obj(doc, result, "serverInfo");
    yyjson_mut_obj_add_str(doc, info, "name", "raddebugger-mcp");
    yyjson_mut_obj_add_str(doc, info, "version", SERVER_VERSION);
    return result;
}

static const Tool *find_tool(const char *name)
{
    for (size_t i = 0; name && i < LIST_COUNT(tools); ++i) {
        if (!strcmp(name, tools[i].name)) {
            return &tools[i];
        }
    }
    return nullptr;
}

static bool dispatch(McpServer *server, yyjson_val *request, const char *method, yyjson_val *id)
{
    if (!id) {
        if (server->protocol_version && !strcmp(method, "notifications/initialized")) {
            server->ready = true;
        }
        return true;
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val *root = envelope(doc, id);
    yyjson_val *params = yyjson_obj_get(request, "params");
    yyjson_mut_val *result = nullptr;
    if (params && !yyjson_is_obj(params)) {
        rpc_error(doc, root, -32602, "Expected an object for params.");
    } else if (!strcmp(method, "initialize")) {
        const char *version = arg_string(params, "protocolVersion");
        if (version && !server->protocol_version &&
            yyjson_is_obj(yyjson_obj_get(params, "capabilities")) &&
            yyjson_is_obj(yyjson_obj_get(params, "clientInfo"))) {
            result = initialize(server, version, doc);
        } else {
            rpc_error(doc, root, -32602, "Invalid or repeated initialize.");
        }
    } else if (!strcmp(method, "ping")) {
        result = yyjson_mut_obj(doc);
    } else if (!server->ready) {
        rpc_error(doc, root, -32000, "Complete MCP initialization first.");
    } else if (!strcmp(method, "tools/list")) {
        result = list_tools(doc);
    } else if (!strcmp(method, "tools/call")) {
        const Tool *tool = find_tool(arg_string(params, "name"));
        if (tool) {
            result = call_tool(server, tool, yyjson_obj_get(params, "arguments"), doc);
            if (!result) {
                rpc_error(doc, root, -32603, "Could not encode the tool result.");
            }
        } else {
            rpc_error(doc, root, -32602, "Unknown tool.");
        }
    } else {
        rpc_error(doc, root, -32601, "Method not found.");
    }
    if (result) {
        yyjson_mut_obj_add_val(doc, root, "result", result);
    }
    bool ok = write_response(doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcp_request(McpServer *server, const char *message, size_t length)
{
    yyjson_doc *input = yyjson_read(message, length, 0);
    if (!input) {
        return invalid_request(-32700, "Could not parse JSON-RPC message.");
    }
    yyjson_val *request = yyjson_doc_get_root(input);
    const char *version = arg_string(request, "jsonrpc");
    const char *method = arg_string(request, "method");
    yyjson_val *id = yyjson_obj_get(request, "id");
    bool valid_id = !id || yyjson_is_int(id) || string_value(id);
    bool valid = yyjson_is_obj(request) && version && !strcmp(version, "2.0") && method && valid_id;
    bool ok = valid ? dispatch(server, request, method, id) :
                      invalid_request(-32600, "Invalid JSON-RPC request.");
    yyjson_doc_free(input);
    return ok;
}
