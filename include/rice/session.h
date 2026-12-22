/* Session: a persistent, file-backed record of one terminal workload.
 *
 * A session is a directory under %LOCALAPPDATA%\rice\sessions\<id>:
 *
 *   meta     atomic text snapshot of the session state
 *   journal  append-only record log (input, output, lifecycle)
 *   lock     OS-level exclusive lock held by the writer
 *   name     optional user label, written without the lock
 *
 * One rice process owns a session for writing; everybody else can inspect
 * it read-only. Recovery is lazy: it happens when a writer takes the lock
 * and finds a session that no live process owns any more.
 */
#ifndef RICE_SESSION_H
#define RICE_SESSION_H

#include "rice/rice.h"

typedef enum {
    RICE_SESSION_INTERACTIVE = 0,
    RICE_SESSION_DISPOSABLE = 1,
} rice_session_type;

typedef enum {
    RICE_SESSION_IDLE = 0,
    RICE_SESSION_RUNNING,
    RICE_SESSION_EXITED,
    RICE_SESSION_CLOSED,
} rice_session_state;

typedef enum {
    RICE_EVENT_META = 1,
    RICE_EVENT_INPUT = 2,
    RICE_EVENT_OUTPUT = 3,
    RICE_EVENT_RUN_START = 4,
    RICE_EVENT_RUN_EXIT = 5,
    RICE_EVENT_ATTACH = 6,
    RICE_EVENT_RESIZE = 7,
    RICE_EVENT_TRUNCATED = 8,
} rice_event_type;

typedef enum {
    RICE_SESSION_OK = 0,
    RICE_SESSION_ERR = -1,
    RICE_SESSION_BUSY = -2,
    RICE_SESSION_NOT_FOUND = -3,
    RICE_SESSION_AMBIGUOUS = -4,
} rice_session_result;

typedef struct rice_session rice_session;

typedef struct {
    char id[32];
    char name[128];
    char path[1024];      /* UTF-8 session directory */
    char shell[128];
    char cwd[1024];
    char exit_reason[32];

    rice_session_type type;
    rice_session_state state;
    bool foreground;
    bool run_active;
    bool journal_enabled;
    bool damaged;

    int exit_code;
    int cols;
    int rows;
    unsigned long long created_ms;
    unsigned long long updated_ms;
    unsigned long long journal_bytes;
    unsigned long long journal_offset;
    unsigned long long seq;
    unsigned long long runs;
    unsigned long long pid;
    unsigned long long max_session;
} rice_session_info;

typedef struct {
    rice_session_type type;
    const char *name;    /* optional label */
    const char *command; /* recorded in the run-start event */
    const char *shell;   /* optional shell name */
    bool journal;        /* false records metadata only */
} rice_session_options;

typedef struct {
    bool journal;
    unsigned long long retention_ms; /* 0 = keep forever */
    unsigned long long max_total;    /* 0 = unlimited */
    unsigned long long max_session;  /* 0 = unlimited */
} rice_session_config;

/* Creates a session, takes its lock and starts a run. */
int rice_session_create(rice_session **out, const rice_session_options *options);

/* Opens an existing session by full id or unique prefix. A write open takes
 * the lock and recovers the session first. */
int rice_session_open(rice_session **out, const char *id, bool write);

/* Appends an event. Only valid on a write session. */
int rice_session_event(rice_session *session, rice_event_type type,
                       const void *data, size_t len);

/* Writes the metadata snapshot (atomic replace). */
int rice_session_snapshot(rice_session *session);

/* Sets or clears the label. Works on a live session: the name is a sidecar
 * file, not part of the locked snapshot. */
int rice_session_set_name(rice_session *session, const char *name);

const char *rice_session_id(const rice_session *session);

/* Finalizes (write) or releases (read-only) a session. */
void rice_session_close(rice_session *session, int exit_code,
                        const char *reason);

/* Reads the session's metadata without taking the lock. */
int rice_session_info_get(rice_session *session, rice_session_info *info);

/* Read-only replay of the journal. The callback gets every intact record
 * from the start of the journal. */
typedef void (*rice_session_record_fn)(void *user, rice_event_type type,
                                       const void *data, size_t len,
                                       unsigned long long ts_ms);
int rice_session_replay(rice_session *session, rice_session_record_fn fn,
                        void *user);

/* Prints a session recording (default: output only; raw: input+output;
 * text: output with ANSI sequences stripped). follow keeps polling while
 * the file grows. */
int rice_session_preview(const char *hint, bool raw, bool text, bool follow);

/* Discovery and management without opening a session. */
typedef int (*rice_session_info_fn)(void *user, const rice_session_info *info);
int rice_session_enumerate(rice_session_info_fn fn, void *user);
int rice_session_find(const char *hint, char *id_out, size_t cap);
int rice_session_rename(const char *hint, const char *name);
int rice_session_delete(const char *hint);

/* Applies retention/size limits to closed sessions. older_ms overrides the
 * configured retention when non-zero; all prunes every closed session.
 * The callback is optional and runs before each deletion. */
int rice_session_prune(bool dry_run, bool all, unsigned long long older_ms,
                       rice_session_info_fn report, void *user);

void rice_session_config_load(rice_session_config *config);

/* `rice sessions ...` command line. */
int rice_session_cli(int argc, char **argv);

#endif /* RICE_SESSION_H */
