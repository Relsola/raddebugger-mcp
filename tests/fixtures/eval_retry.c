#include "rad/session.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum { LEGACY, PENDING_THEN_READY, UNREADABLE, ALWAYS_PENDING, MOVED } Scenario;

static const char stopped[] = "state:\n{\n running: 0\n run_gen: 2\n stop_count: 3\n"
                              " threads:\n {\n  {\n  }\n }\n locals:\n {\n }\n}\n";
static const char running[] = "state:\n{\n running: 1\n run_gen: 3\n stop_count: 3\n"
                              " threads:\n {\n  {\n  }\n }\n locals:\n {\n }\n}\n";
static Scenario scenario;
static unsigned eval_calls;

static void check(bool success, const char *condition)
{
    if (!success) {
        fprintf(stderr, "Scenario %d failed: %s\n", scenario, condition);
        exit(1);
    }
}

#define CHECK(condition) check((condition), #condition)

bool win_alive(const WinProcess *process)
{
    return process->pid == 42;
}

bool win_tcp_owner(uint16_t port, DWORD *pid, DWORD *error)
{
    (void)port;
    (void)error;
    *pid = 42;
    return true;
}

bool win_capture(const char *const *args, DWORD timeout_ms, char *out, size_t capacity,
                 DWORD *error)
{
    if (!strcmp(args[3], "state")) {
        return snprintf(out, capacity, "%s", scenario == MOVED && eval_calls ? running : stopped) >= 0;
    }

    CHECK(!strcmp(args[3], "-- eval (sample);state"));
    ++eval_calls;
    const char *status = " memory_status: \"pending\"\n";
    const char *value = "0";
    if (scenario == LEGACY) {
        status = "";
        value = "17";
    } else if (scenario == UNREADABLE) {
        status = " memory_status: \"unreadable\"\n";
    } else if (scenario == PENDING_THEN_READY && eval_calls > 1) {
        status = " memory_status: \"ready\"\n";
        value = "17";
    } else if (scenario == ALWAYS_PENDING && eval_calls > 1) {
        CHECK(timeout_ms <= 500);
        if (timeout_ms <= 80) {
            Sleep(timeout_ms);
            *error = WAIT_TIMEOUT;
            return false;
        }
        Sleep(80);
    }
    int length = snprintf(out, capacity, "eval:\n{\n value: \"%s\"\n type: \"int32\"\n msgs: \"\"\n%s}\n%s",
                          value, status, stopped);
    CHECK(length > 0 && (size_t)length < capacity);
    return true;
}

int main(void)
{
    RadSession session = {.process.pid = 42, .port = 7423};
    const char *stop = "42.2.3";
    RadValue value;
    RadError error;

    scenario = LEGACY;
    CHECK(rad_eval(&session, "sample", stop, &value, &error));
    CHECK(eval_calls == 1 && value.memory_status == RAD_MEMORY_UNKNOWN);

    scenario = PENDING_THEN_READY;
    eval_calls = 0;
    CHECK(rad_eval(&session, "sample", stop, &value, &error));
    CHECK(eval_calls == 2 && value.memory_status == RAD_MEMORY_READY && !strcmp(value.value, "17"));

    scenario = UNREADABLE;
    eval_calls = 0;
    CHECK(!rad_eval(&session, "sample", stop, &value, &error));
    CHECK(eval_calls == 1 && !strcmp(error.code, "memory_unreadable"));

    scenario = MOVED;
    eval_calls = 0;
    CHECK(!rad_eval(&session, "sample", stop, &value, &error));
    CHECK(eval_calls == 1 && !strcmp(error.code, "stale_stop"));

    scenario = ALWAYS_PENDING;
    eval_calls = 0;
    ULONGLONG started = GetTickCount64();
    CHECK(!rad_eval(&session, "sample", stop, &value, &error));
    CHECK(eval_calls > 1 && !strcmp(error.code, "memory_timeout"));
    CHECK(GetTickCount64() - started < 1500);
    puts("RETRY legacy, pending to ready, unreadable, stop change and deadline verified");
    return 0;
}
