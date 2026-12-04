#include "rad/session.h"
#include "rad/reply.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { RAD_REPLY_CAP = 128 * 1024, RAD_IPC_TIMEOUT = 1800, RAD_MEMORY_WAIT = 500 };
static const char project_file[] = "session.raddbg";
static const char user_file[] = "session.raddbg_user";

bool rad_error(RadError *error, const char *code, const char *message)
{
    error->code = code;
    snprintf(error->message, sizeof(error->message), "%s", message);
    return false;
}

static bool fail_win(RadError *error, const char *code, const char *what, DWORD status)
{
    error->code = code;
    snprintf(error->message, sizeof(error->message), "%s (Windows error %lu).", what, status);
    return false;
}

static bool private_path(const RadSession *session, const char *name, char out[WIN_PATH_CAP])
{
    return snprintf(out, WIN_PATH_CAP, "%s\\%s", session->directory, name) < WIN_PATH_CAP;
}

void rad_close(RadSession *session)
{
    win_close(&session->process);
    if (session->directory[0]) {
        char file[WIN_PATH_CAP];
        if (private_path(session, project_file, file)) {
            win_delete_file(file);
        }
        if (private_path(session, user_file, file)) {
            win_delete_file(file);
        }
        win_remove_directory(session->directory);
        session->directory[0] = '\0';
    }
    session->port = 0;
    session->control = false;
}

static bool session_available(RadSession *session, RadError *error)
{
    if (win_alive(&session->process)) {
        return rad_error(error, "session_active", "Close the active debug session first.");
    }
    rad_close(session);
    return true;
}

static bool has_control(const RadSession *session, RadError *error)
{
    if (!session->port) {
        return rad_error(error, "no_session", "Launch or connect a debug session first.");
    }
    return session->control ||
           rad_error(error, "read_only", "This session was connected for observation.");
}

static bool listener(uint16_t port, DWORD *pid, RadError *error)
{
    DWORD status = 0;
    return win_tcp_owner(port, pid, &status) ||
           fail_win(error, "listener_query_failed", "Could not identify the IPC listener", status);
}

static bool ipc_command_before(const RadSession *session, const char *command, char *reply,
                               size_t capacity, ULONGLONG deadline, RadError *error)
{
    if (!session->port) {
        return rad_error(error, "no_session", "Launch or connect a debug session first.");
    }
    if (!win_alive(&session->process)) {
        return rad_error(error, "debugger_exited", "The RAD Debugger process exited.");
    }
    DWORD owner = 0;
    if (!listener(session->port, &owner, error)) {
        return false;
    }
    if (owner != session->process.pid) {
        return rad_error(error, "listener_changed", "The IPC endpoint has changed ownership.");
    }

    char address[48];
    snprintf(address, sizeof(address), "--ipc_addr=127.0.0.1:%u", (unsigned)session->port);
    const char *args[] = {session->executable, "--ipc", address, command, nullptr};
    DWORD wait_ms = RAD_IPC_TIMEOUT;
    if (deadline) {
        ULONGLONG now = GetTickCount64();
        if (now >= deadline) {
            return rad_error(error, "ipc_timeout", "RAD IPC deadline expired.");
        }
        if (deadline - now < wait_ms) {
            wait_ms = (DWORD)(deadline - now);
        }
    }
    DWORD status = 0;
    if (!win_capture(args, wait_ms, reply, capacity, &status)) {
        if (status == WAIT_TIMEOUT) {
            return rad_error(error, "ipc_timeout", "RAD IPC timed out. Refresh state before retrying a command.");
        }
        if (status == ERROR_BUFFER_OVERFLOW) {
            return rad_error(error, "ipc_reply_too_large", "RAD IPC exceeded the reply buffer.");
        }
        return fail_win(error, "ipc_failed", "RAD IPC request failed", status);
    }
    if (!reply[0] || !strncmp(reply, "ERROR:", 6)) {
        return rad_error(error, "ipc_failed", reply[0] ? reply : "RAD IPC returned no reply.");
    }
    return true;
}

static bool ipc_command(const RadSession *session, const char *command, char *reply,
                        size_t capacity, RadError *error)
{
    return ipc_command_before(session, command, reply, capacity, 0, error);
}

bool rad_paused(const RadState *state)
{
    return !state->running && state->stop_count && state->threads;
}

void rad_stop_id(const RadSession *session, const RadState *state, char out[RAD_STOP_ID_CAP])
{
    snprintf(out, RAD_STOP_ID_CAP, "%lu.%" PRIu64 ".%" PRIu64, session->process.pid,
             state->run_gen, state->stop_count);
}

static bool read_state_before(const RadSession *session, RadState *state, ULONGLONG deadline,
                              RadError *error)
{
    char text[RAD_REPLY_CAP];
    return ipc_command_before(session, "state", text, sizeof(text), deadline, error) &&
           (rad_read_state(text, state) ||
            rad_error(error, "incompatible_rad", "This RAD build did not return the expected IPC state."));
}

static bool read_state(const RadSession *session, RadState *state, RadError *error)
{
    return read_state_before(session, state, 0, error);
}

static void source_location(const RadSession *session, RadState *state)
{
    if (rad_paused(state) && state->ip && state->line) {
        char command[72], text[RAD_REPLY_CAP];
        snprintf(command, sizeof(command), "line_from_vaddr 0x%" PRIx64, state->ip);
        RadError ignored = {0};
        if (ipc_command(session, command, text, sizeof(text), &ignored)) {
            rad_read_location(text, state);
        }
    }
}

bool rad_state(const RadSession *session, RadState *state, RadError *error)
{
    if (!read_state(session, state, error)) {
        return false;
    }
    source_location(session, state);
    return true;
}

static bool wait_for_stop(const RadSession *session, const RadState *before, DWORD wait_ms,
                          RadState *state, RadError *error)
{
    ULONGLONG deadline = GetTickCount64() + wait_ms;
    for (;;) {
        if (!read_state(session, state, error)) {
            return false;
        }
        if (!state->running && state->stop_count != before->stop_count) {
            source_location(session, state);
            return true;
        }
        if (GetTickCount64() >= deadline) {
            state->timed_out = true;
            return true;
        }
        Sleep(80);
    }
}

static bool write_setting(FILE *file, const char *key, const char *value)
{
    fprintf(file, " %s: \"", key);
    for (const char *p = value; *p; ++p) {
        if (*p == '"' || *p == '\\') {
            fputc('\\', file);
        }
        fputc(*p, file);
    }
    fputs("\"\n", file);
    return !ferror(file);
}

static FILE *open_config(const char *path)
{
    wchar_t wide[WIN_PATH_CAP];
    FILE *file = nullptr;
    if (win_utf16(path, wide, WIN_PATH_CAP)) {
        _wfopen_s(&file, wide, L"wb");
    }
    return file;
}

static bool create_configs(const char *project, const char *user, const char *program,
                           const char *cwd, const char *args, const char *input)
{
    FILE *file = open_config(user);
    if (!file) {
        return false;
    }
    bool user_written = fputs("// raddbg 0.9.30 user file\ncheck_for_updates: 0\n", file) >= 0;
    if (fclose(file) || !user_written) {
        return false;
    }
    file = open_config(project);
    if (!file) {
        return false;
    }
    fputs("// raddbg 0.9.30 project file\nname: \"MCP Debug Session\"\ntarget:\n{\n", file);
    write_setting(file, "executable", program);
    write_setting(file, "working_directory", cwd);
    write_setting(file, "arguments", args);
    if (*input) {
        write_setting(file, "stdin_path", input);
    }
    fputs(" debug_subprocesses: 0\n enabled: 1\n}\n", file);
    bool project_written = !ferror(file);
    return !fclose(file) && project_written;
}

static bool configure(const RadLaunch *launch, const char *project, const char *user,
                      RadError *error)
{
    char program[WIN_PATH_CAP], cwd[WIN_PATH_CAP], input[WIN_PATH_CAP] = {0};
    char args[WIN_COMMAND_CAP];
    if (!win_path(launch->program, false, program)) {
        return rad_error(error, "bad_program", "The program file could not be resolved.");
    }
    if (launch->cwd) {
        if (!win_path(launch->cwd, true, cwd)) {
            return rad_error(error, "bad_cwd", "The working directory could not be resolved.");
        }
    } else {
        memcpy(cwd, program, strlen(program) + 1);
        char *slash = strrchr(cwd, '\\');
        if (slash) {
            slash[1] = '\0';
        }
    }
    if (launch->stdin_file && !win_path(launch->stdin_file, false, input)) {
        return rad_error(error, "bad_stdin_file", "The stdin file could not be resolved.");
    }
    if (!win_args(launch->argv, args, sizeof(args))) {
        return rad_error(error, "bad_arguments", "The target command line is too long.");
    }
    return create_configs(project, user, program, cwd, args, input) ||
           rad_error(error, "config_failed", "Could not write the temporary RAD configuration.");
}

static bool start_on_port(RadSession *session, const RadLaunch *launch, uint16_t port,
                          RadState *state, RadError *error)
{
    DWORD owner = 0, status = 0;
    if (!listener(port, &owner, error)) {
        return false;
    }
    if (owner) {
        return rad_error(error, "port_in_use", "The launch port is already listening. Connect to it or select another launch port.");
    }
    char project[WIN_PATH_CAP], user[WIN_PATH_CAP];
    if (!win_make_session_directory(session->directory) ||
        !private_path(session, project_file, project) || !private_path(session, user_file, user)) {
        return rad_error(error, "config_failed", "Could not create a temporary RAD session directory.");
    }
    if (!configure(launch, project, user, error)) {
        return false;
    }

    char port_option[32], user_option[WIN_PATH_CAP + 16], project_option[WIN_PATH_CAP + 16];
    snprintf(port_option, sizeof(port_option), "--ipc_port=%u", (unsigned)port);
    snprintf(user_option, sizeof(user_option), "--user=%s", user);
    snprintf(project_option, sizeof(project_option), "--project=%s", project);
    const char *args[] = {session->executable, port_option, user_option, project_option,
                          launch->visible ? nullptr : "--hide_ui", nullptr};
    if (!win_start(args, session->directory, &session->process, &status)) {
        return fail_win(error, "debugger_launch_failed", "Could not start RAD Debugger", status);
    }
    session->port = port;
    session->control = true;

    ULONGLONG deadline = GetTickCount64() + 6500;
    for (;;) {
        if (!listener(port, &owner, error)) {
            return false;
        }
        if (owner && owner != session->process.pid) {
            return rad_error(error, "port_in_use", "A different process acquired the launch port.");
        }
        if (!win_alive(&session->process) || GetTickCount64() >= deadline) {
            break;
        }
        if (owner && read_state(session, state, error)) {
            return true;
        }
        Sleep(80);
    }
    if (error->code) {
        return false;
    }
    return rad_error(error, "debugger_not_ready", "RAD exited or did not become ready.");
}

static bool start_session(RadSession *session, const RadLaunch *launch, RadState *state,
                          RadError *error)
{
    if (session->launch_port) {
        return start_on_port(session, launch, session->launch_port, state, error);
    }

    // The probe socket must close before RAD can bind, so retry if ownership changes.
    for (unsigned attempt = 0; attempt < 4; ++attempt) {
        uint16_t port = 0;
        DWORD status = 0;
        if (!win_choose_tcp_port(&port, &status)) {
            return fail_win(error, "port_allocation_failed", "Could not select a RAD IPC port", status);
        }
        if (start_on_port(session, launch, port, state, error)) {
            return true;
        }
        if (!error->code || strcmp(error->code, "port_in_use") != 0) {
            return false;
        }
        rad_close(session);
        *error = (RadError){0};
    }
    return rad_error(error, "port_in_use", "RAD could not acquire an automatically selected port after four attempts.");
}

bool rad_launch(RadSession *session, const RadLaunch *launch, RadState *state, RadError *error)
{
    if (!session_available(session, error)) {
        return false;
    }
    RadState before;
    char acknowledgement[256];
    if (!start_session(session, launch, &before, error) ||
        !ipc_command(session, "launch_and_step_into", acknowledgement, sizeof(acknowledgement), error) ||
        !wait_for_stop(session, &before, 6500, state, error)) {
        rad_close(session);
        return false;
    }
    if (state->timed_out && !state->running && !state->threads) {
        rad_close(session);
        return rad_error(error, "target_did_not_start", "RAD did not report a started target or an entry stop.");
    }
    return true;
}

bool rad_connect(RadSession *session, uint16_t port, bool control, RadState *state, RadError *error)
{
    if (!session_available(session, error)) {
        return false;
    }
    DWORD pid = 0, status = 0;
    if (!listener(port, &pid, error)) {
        return false;
    }
    if (!pid) {
        return rad_error(error, "no_listener", "No RAD Debugger is listening on that port.");
    }
    if (!win_open_rad(pid, session->executable, &session->process, &status)) {
        return fail_win(error, "unexpected_listener", "The listener is not the configured raddbg executable", status);
    }
    session->port = port;
    session->control = control;
    if (!rad_state(session, state, error)) {
        rad_close(session);
        return false;
    }
    return true;
}

static bool ipc_argument(const char *text)
{
    for (const unsigned char *p = (const unsigned char *)text; *p; ++p) {
        if (*p == ';' || *p < 32 || *p == 127) {
            return false;
        }
    }
    return *text != '\0';
}

static bool source_command(const char *operation, const char *file, uint32_t line,
                           char *command, size_t capacity, RadError *error)
{
    char path[WIN_PATH_CAP];
    if (!file || !line || !win_path(file, false, path) || !ipc_argument(path) || strstr(path, "  ")) {
        return rad_error(error, "bad_source_path", "Provide an existing source file and positive line number. Avoid IPC delimiters and repeated spaces.");
    }
    for (char *p = path; *p; ++p) {
        if (*p == '\\') {
            *p = '/';
        }
    }
    snprintf(command, capacity, "%s %s:%" PRIu32, operation, path, line);
    return true;
}

bool rad_set_breakpoint(const RadSession *session, const char *file, uint32_t line,
                        uint64_t address, char id[24], RadError *error)
{
    if (!has_control(session, error)) {
        return false;
    }
    char command[WIN_PATH_CAP + 64], text[256];
    if ((address && (file || line)) || (!address && (!file || !line))) {
        return rad_error(error, "invalid_arguments", "Provide either file and line or a hexadecimal address.");
    }
    if (address) {
        snprintf(command, sizeof(command), "add_breakpoint --expr=0x%" PRIx64, address);
    } else if (!source_command("add_breakpoint", file, line, command, sizeof(command), error)) {
        return false;
    }
    if (!ipc_command(session, command, text, sizeof(text), error)) {
        return false;
    }
    size_t digits = strspn(text + 1, "0123456789abcdefABCDEF");
    if (text[0] != '$' || !digits || digits > 16 || text[digits + 1 + strspn(text + digits + 1, "\r\n")]) {
        return rad_error(error, "breakpoint_not_added", "RAD returned no breakpoint ID. An identical breakpoint may already exist.");
    }
    memcpy(id, text, digits + 1);
    id[digits + 1] = '\0';
    return true;
}

bool rad_remove_breakpoint(const RadSession *session, const char *id, RadError *error)
{
    if (!has_control(session, error)) {
        return false;
    }
    if (id[0] != '$' || !id[1] || strlen(id) > 17 ||
        id[1 + strspn(id + 1, "0123456789abcdefABCDEF")]) {
        return rad_error(error, "bad_breakpoint_id", "Use a breakpoint ID returned by debug_set_breakpoint.");
    }
    char command[48], reply[256];
    snprintf(command, sizeof(command), "remove_breakpoint %s", id);
    return ipc_command(session, command, reply, sizeof(reply), error);
}

bool rad_run(const RadSession *session, RadAction action, const char *file, uint32_t line,
             DWORD wait_ms, RadState *state, RadError *error)
{
    static const char *const commands[] = {
        "continue", "step_into", "step_over", "step_out", "halt",
        "run_to_line", "step_into_inst", "step_over_inst", "restart",
    };
    RadState before;
    if (!has_control(session, error) || !read_state(session, &before, error)) {
        return false;
    }
    if (action == RAD_RESTART && !session->process.job) {
        return rad_error(error, "requires_managed_session", "Restart is available for a target launched by this MCP.");
    }
    if ((action == RAD_PAUSE && !before.running) ||
        (action != RAD_PAUSE && action != RAD_RESTART && !rad_paused(&before))) {
        return rad_error(error, "invalid_target_state", "Pause requires a running target. Continue and step require a live stop.");
    }
    if (action != RAD_RUN_TO_LINE && (file || line)) {
        return rad_error(error, "invalid_arguments", "Use file and line with run_to_line.");
    }
    char location[WIN_PATH_CAP + 64], reply[256];
    const char *command = commands[action];
    if (action == RAD_RUN_TO_LINE) {
        if (!source_command(command, file, line, location, sizeof(location), error)) {
            return false;
        }
        command = location;
    }
    return ipc_command(session, command, reply, sizeof(reply), error) &&
           wait_for_stop(session, &before, wait_ms, state, error);
}

bool rad_list(const RadSession *session, RadListKind kind, size_t offset, size_t limit,
              RadList *list, RadError *error)
{
    char text[RAD_REPLY_CAP];
    return ipc_command(session, "state", text, sizeof(text), error) &&
           (rad_read_list(text, kind, offset, limit, list) ||
            rad_error(error, "incompatible_rad", "RAD's state reply did not contain the expected list."));
}

static bool paused_state(const RadSession *session, const char *expected_stop,
                         RadState *state, char stop[RAD_STOP_ID_CAP], ULONGLONG deadline,
                         RadError *error)
{
    if (!read_state_before(session, state, deadline, error)) {
        return false;
    }
    bool paused = rad_paused(state);
    rad_stop_id(session, state, stop);
    if (expected_stop && (!paused || strcmp(stop, expected_stop))) {
        return rad_error(error, "stale_stop", "The target moved. Refresh its stop state before inspecting.");
    }
    return paused || rad_error(error, "target_not_paused", "This inspection requires a live stop.");
}

enum { RAD_NATIVE_BATCH_CAP = 2 * RAD_STACK_CAP };

static bool eval_batch(const RadSession *session, const char *const *expressions, size_t count,
                       const char *expected_stop, int thread_index, RadValue *values,
                       char stop[RAD_STOP_ID_CAP], ULONGLONG deadline, RadError *error)
{
    if (!count || count > RAD_NATIVE_BATCH_CAP) {
        return rad_error(error, "invalid_arguments", "Expression batch size is out of range.");
    }

    char command[RAD_NATIVE_BATCH_CAP * 1040 + 8];
    size_t used = 0;
    for (size_t i = 0; i < count; ++i) {
        const char *expr = expressions[i];
        if (!ipc_argument(expr) || strlen(expr) > 1024) {
            return rad_error(error, "bad_expression", "Use nonempty, single-line expressions without semicolons.");
        }
        // Use RAD's option terminator before each command so tokens such as - and / reach the evaluator.
        used += (size_t)snprintf(command + used, sizeof(command) - used, "-- eval (%s);", expr);
    }
    memcpy(command + used, "state", sizeof("state"));

    RadState before, after;
    if (!paused_state(session, expected_stop, &before, stop, deadline, error)) {
        return false;
    }
    if (thread_index >= 0 && (size_t)thread_index >= before.threads) {
        return rad_error(error, "unknown_thread", "Use a current thread index from debug_list.");
    }
    char reply[RAD_REPLY_CAP];
    if (!ipc_command_before(session, command, reply, sizeof(reply), deadline, error)) {
        return false;
    }

    // Read the stop again in RAD's last reply block, in the same IPC request as the evaluations.
    char *cursor = reply;
    char *parts[RAD_NATIVE_BATCH_CAP];
    for (size_t i = 0; i < count; ++i) {
        parts[i] = rad_take_reply(&cursor, "eval");
        if (!parts[i]) {
            return rad_error(error, "eval_failed", "RAD did not return one evaluation per expression.");
        }
    }
    char *last = rad_take_reply(&cursor, "state");
    if (!last || !rad_read_state(last, &after)) {
        return rad_error(error, "eval_failed", "RAD did not return the closing stop snapshot.");
    }
    if (!rad_paused(&after) || before.stop_count != after.stop_count || before.run_gen != after.run_gen) {
        return rad_error(error, "stale_stop", "The target moved during evaluation.");
    }
    for (size_t i = 0; i < count; ++i) {
        if (!rad_read_value(parts[i], &values[i])) {
            return rad_error(error, "eval_failed", "RAD did not return a complete evaluation.");
        }
    }
    return true;
}

static bool memory_pending(const RadValue *values, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        if (values[i].memory_status == RAD_MEMORY_PENDING) {
            return true;
        }
    }
    return false;
}

bool rad_eval_many(const RadSession *session, const char *const *expressions, size_t count,
                   const char *expected_stop, RadValue *values, char stop[RAD_STOP_ID_CAP],
                   RadError *error)
{
    if (count > RAD_EVAL_CAP) {
        return rad_error(error, "invalid_arguments", "Expression batch size is out of range.");
    }
    if (!eval_batch(session, expressions, count, expected_stop, -1, values, stop, 0, error)) {
        return false;
    }

    ULONGLONG deadline = GetTickCount64() + RAD_MEMORY_WAIT;
    while (memory_pending(values, count) && GetTickCount64() < deadline) {
        char sampled_stop[RAD_STOP_ID_CAP];
        RadValue latest[RAD_EVAL_CAP];
        RadError retry_error = {0};
        // Keep the results together in one reply instead of mixing batches.
        if (!eval_batch(session, expressions, count, stop, -1, latest, sampled_stop, deadline, &retry_error)) {
            if (retry_error.code && !strcmp(retry_error.code, "ipc_timeout")) {
                break;
            }
            *error = retry_error;
            return false;
        }
        memcpy(values, latest, count * sizeof(*values));
    }
    return true;
}

bool rad_check_value(const RadValue *value, RadError *error)
{
    if (value->memory_status == RAD_MEMORY_PENDING) {
        return rad_error(error, "memory_timeout", "RAD did not provide current memory before the evaluation deadline.");
    }
    if (value->memory_status == RAD_MEMORY_UNREADABLE) {
        return rad_error(error, "memory_unreadable", "RAD could not read memory needed for the expression.");
    }
    return !value->diagnostics[0] || rad_error(error, "eval_diagnostic", value->diagnostics);
}

bool rad_eval(const RadSession *session, const char *expression, const char *expected_stop,
              RadValue *value, RadError *error)
{
    char stop[RAD_STOP_ID_CAP];
    return rad_eval_many(session, &expression, 1, expected_stop, value, stop, error) &&
           rad_check_value(value, error);
}

static bool evaluated_address(const RadValue *value, uint64_t *address)
{
    if (value->memory_status > RAD_MEMORY_READY || value->diagnostics[0] ||
        value->value[0] < '0' || value->value[0] > '9') {
        return false;
    }
    char *end = nullptr;
    *address = strtoull(value->value, &end, 10);
    return end && !*end && *address;
}

bool rad_stack(const RadSession *session, int thread_index, size_t offset, size_t limit,
               const char *expected_stop, RadStack *stack, RadError *error)
{
    char root[56];
    if (thread_index < 0) {
        snprintf(root, sizeof(root), "query:call_stack");
    } else {
        snprintf(root, sizeof(root), "query:threads[%d].call_stack", thread_index);
    }
    char queries[RAD_NATIVE_BATCH_CAP][100];
    const char *expressions[RAD_NATIVE_BATCH_CAP];
    for (size_t i = 0; i < limit; ++i) {
        size_t index = 2 * i;
        snprintf(queries[index], sizeof(queries[index]), "%s[%zu].address", root, offset + i);
        snprintf(queries[index + 1], sizeof(queries[index + 1]), "(uint64)%s[%zu].address", root, offset + i);
        expressions[index] = queries[index];
        expressions[index + 1] = queries[index + 1];
    }
    RadValue values[RAD_NATIVE_BATCH_CAP];
    char original_stop[RAD_STOP_ID_CAP];
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        if (!eval_batch(session, expressions, 2 * limit, expected_stop, thread_index, values, stack->stop_id, 0, error)) {
            return false;
        }
        stack->count = 0;
        for (size_t i = 0; i < limit; ++i) {
            RadFrame *frame = &stack->frames[i];
            size_t index = 2 * i;
            if (values[index].memory_status > RAD_MEMORY_READY || values[index].diagnostics[0] ||
                !evaluated_address(&values[index + 1], &frame->address)) {
                break;
            }
            snprintf(frame->function, sizeof(frame->function), "%s", values[index].value);
            ++stack->count;
        }
        if (offset || stack->count) {
            return true;
        }
        // RAD can populate an unselected thread's stack cache after the first request.
        snprintf(original_stop, sizeof(original_stop), "%s", stack->stop_id);
        expected_stop = original_stop;
    }
    return rad_error(error, "stack_unavailable", "RAD did not provide stack frames for this thread at the current stop.");
}

bool rad_select_frame(const RadSession *session, unsigned unwind_count, uint64_t expected_address,
                      const char *expected_stop, RadFrame *frame, char stop[RAD_STOP_ID_CAP],
                      RadError *error)
{
    RadState before;
    char original_stop[RAD_STOP_ID_CAP], command[80], reply[256];
    if (!has_control(session, error) || !paused_state(session, expected_stop, &before, original_stop, 0, error)) {
        return false;
    }
    snprintf(command, sizeof(command), "select_unwind --unwind_count=%u", unwind_count);
    if (!ipc_command(session, command, reply, sizeof(reply), error)) {
        return false;
    }

    const char *expressions[] = {"rip", "symbolof(rip)"};
    RadValue rendered[2];
    if (!rad_eval_many(session, expressions, 2, original_stop, rendered, stop, error)) {
        return false;
    }
    if (rendered[0].memory_status > RAD_MEMORY_READY && !rad_check_value(&rendered[0], error)) {
        return false;
    }
    if (!evaluated_address(&rendered[0], &frame->address)) {
        return rad_error(error, "unknown_frame", "RAD did not return the selected frame's instruction address.");
    }
    if (expected_address && frame->address != expected_address) {
        error->code = "frame_mismatch";
        snprintf(error->message, sizeof(error->message), "RAD selected 0x%" PRIx64 ", expected 0x%" PRIx64 ".",
                 frame->address, expected_address);
        return false;
    }
    const char *function = rendered[1].memory_status <= RAD_MEMORY_READY ? rendered[1].value : "";
    snprintf(frame->function, sizeof(frame->function), "%s", function);
    return true;
}

bool rad_ui(const RadSession *session, bool visible, RadError *error)
{
    char reply[256];
    return has_control(session, error) &&
           ipc_command(session, visible ? "show_ui" : "hide_ui", reply, sizeof(reply), error);
}
