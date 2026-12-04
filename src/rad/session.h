#pragma once

#include "platform/win32.h"

enum {
    RAD_LOCALS_CAP = 24, RAD_LOCAL_NAME_CAP = 96, RAD_STOP_ID_CAP = 80,
    RAD_LIST_CAP = 16, RAD_STACK_CAP = 12, RAD_EVAL_CAP = 8,
};

typedef struct {
    const char *code;
    char message[400];
} RadError;

typedef struct {
    WinProcess process;
    char executable[WIN_PATH_CAP];
    char directory[WIN_PATH_CAP];
    uint16_t launch_port;
    uint16_t port;
    bool control;
} RadSession;

typedef struct {
    bool running;
    bool timed_out;
    uint64_t stop_count;
    uint64_t run_gen;
    uint64_t ip;
    uint64_t line;
    size_t threads;
    size_t local_count;
    bool locals_truncated;
    char version[180];
    char reason[300];
    char function[180];
    char file[WIN_PATH_CAP];
    char locals[RAD_LOCALS_CAP][RAD_LOCAL_NAME_CAP];
} RadState;

typedef enum {
    RAD_MEMORY_UNKNOWN, RAD_MEMORY_READY, RAD_MEMORY_PENDING, RAD_MEMORY_UNREADABLE,
} RadMemoryStatus;

typedef struct {
    char value[2200];
    char type[520];
    char diagnostics[1300];
    RadMemoryStatus memory_status;
} RadValue;

typedef enum { RAD_THREADS, RAD_MODULES, RAD_BREAKPOINTS } RadListKind;

typedef struct {
    char name[WIN_PATH_CAP];
    uint64_t id, address, end_address, line;
    bool is_expression;
} RadItem;

typedef struct {
    RadItem items[RAD_LIST_CAP];
    size_t count, total;
} RadList;

typedef struct {
    char function[2200];
    uint64_t address;
} RadFrame;

typedef struct {
    RadFrame frames[RAD_STACK_CAP];
    size_t count;
    char stop_id[RAD_STOP_ID_CAP];
} RadStack;

typedef struct {
    const char *program;
    const char *cwd;
    const char *stdin_file;
    const char *const *argv;
    bool visible;
} RadLaunch;

typedef enum {
    RAD_CONTINUE, RAD_STEP_INTO, RAD_STEP_OVER, RAD_STEP_OUT, RAD_PAUSE,
    RAD_RUN_TO_LINE, RAD_STEP_INTO_INST, RAD_STEP_OVER_INST, RAD_RESTART,
} RadAction;

bool rad_error(RadError *error, const char *code, const char *message);
bool rad_launch(RadSession *session, const RadLaunch *launch, RadState *state, RadError *error);
bool rad_connect(RadSession *session, uint16_t port, bool control, RadState *state, RadError *error);
bool rad_state(const RadSession *session, RadState *state, RadError *error);
bool rad_set_breakpoint(const RadSession *session, const char *file, uint32_t line,
                        uint64_t address, char id[24], RadError *error);
bool rad_remove_breakpoint(const RadSession *session, const char *id, RadError *error);
bool rad_run(const RadSession *session, RadAction action, const char *file, uint32_t line,
             DWORD wait_ms, RadState *state, RadError *error);
bool rad_list(const RadSession *session, RadListKind kind, size_t offset, size_t limit,
              RadList *list, RadError *error);
bool rad_stack(const RadSession *session, int thread_index, size_t offset, size_t limit,
               const char *expected_stop, RadStack *stack, RadError *error);
bool rad_eval_many(const RadSession *session, const char *const *expressions, size_t count,
                   const char *expected_stop, RadValue *values, char stop[RAD_STOP_ID_CAP],
                   RadError *error);
bool rad_select_frame(const RadSession *session, unsigned unwind_count, uint64_t expected_address,
                      const char *expected_stop, RadFrame *frame, char stop[RAD_STOP_ID_CAP],
                      RadError *error);
bool rad_eval(const RadSession *session, const char *expression, const char *expected_stop,
              RadValue *value, RadError *error);
bool rad_check_value(const RadValue *value, RadError *error);
bool rad_ui(const RadSession *session, bool visible, RadError *error);
bool rad_paused(const RadState *state);
void rad_stop_id(const RadSession *session, const RadState *state, char out[RAD_STOP_ID_CAP]);
void rad_close(RadSession *session);
