/* `rice sessions ...`: list, inspect, preview, rename, delete and prune.
 *
 * Everything here reads the session directories directly; only rename,
 * delete and prune write, and only when no live owner holds the lock.
 */

#include "rice/session.h"

#include <windows.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define POS_MAX 64

typedef struct {
    rice_session_info *items;
    size_t count;
    size_t cap;
} info_list;

typedef struct {
    bool json;
    bool raw;
    bool text;
    bool follow;
    bool dry_run;
    bool all;
    bool clear;
    unsigned long long older_ms;
    const char *state;
    const char *type;
    const char *positional[POS_MAX];
    int positional_count;
} cli_args;

static const char *type_name(rice_session_type type)
{
    return type == RICE_SESSION_DISPOSABLE ? "disposable" : "interactive";
}

static const char *state_name(rice_session_state state)
{
    switch (state) {
    case RICE_SESSION_IDLE:
        return "idle";
    case RICE_SESSION_RUNNING:
        return "running";
    case RICE_SESSION_EXITED:
        return "exited";
    default:
        return "closed";
    }
}

static unsigned long long cli_now_ms(void)
{
    FILETIME ft;
    ULARGE_INTEGER value;

    GetSystemTimeAsFileTime(&ft);
    value.LowPart = ft.dwLowDateTime;
    value.HighPart = ft.dwHighDateTime;
    return (value.QuadPart - 116444736000000000ULL) / 10000ULL;
}

static void format_age(unsigned long long stamp, char *out, size_t cap)
{
    unsigned long long seconds;
    unsigned long long now = cli_now_ms();

    if (!stamp || now < stamp) {
        snprintf(out, cap, "-");
        return;
    }
    seconds = (now - stamp) / 1000ULL;
    if (seconds < 60)
        snprintf(out, cap, "%llus", seconds);
    else if (seconds < 3600)
        snprintf(out, cap, "%llum", seconds / 60);
    else if (seconds < 86400)
        snprintf(out, cap, "%lluh", seconds / 3600);
    else
        snprintf(out, cap, "%llud", seconds / 86400);
}

static void format_size(unsigned long long bytes, char *out, size_t cap)
{
    if (bytes >= 1024ULL * 1024ULL * 1024ULL)
        snprintf(out, cap, "%.1f GiB", (double)bytes / (1024.0 * 1024.0 * 1024.0));
    else if (bytes >= 1024ULL * 1024ULL)
        snprintf(out, cap, "%.1f MiB", (double)bytes / (1024.0 * 1024.0));
    else if (bytes >= 1024ULL)
        snprintf(out, cap, "%.1f KiB", (double)bytes / 1024.0);
    else
        snprintf(out, cap, "%llu B", bytes);
}

static void format_time(unsigned long long ms, char *out, size_t cap)
{
    time_t stamp = (time_t)(ms / 1000ULL);
    struct tm *tm = localtime(&stamp);

    if (!ms || !tm) {
        snprintf(out, cap, "-");
        return;
    }
    strftime(out, cap, "%Y-%m-%d %H:%M:%S", tm);
}

static void json_string(const char *text)
{
    const unsigned char *p = (const unsigned char *)text;

    putchar('"');
    while (*p) {
        switch (*p) {
        case '"':
            fputs("\\\"", stdout);
            break;
        case '\\':
            fputs("\\\\", stdout);
            break;
        case '\n':
            fputs("\\n", stdout);
            break;
        case '\r':
            fputs("\\r", stdout);
            break;
        case '\t':
            fputs("\\t", stdout);
            break;
        default:
            if (*p < 0x20)
                printf("\\u%04x", *p);
            else
                putchar(*p);
            break;
        }
        p++;
    }
    putchar('"');
}

static void print_info_json(const rice_session_info *info)
{
    printf("{\"id\":");
    json_string(info->id);
    printf(",\"name\":");
    json_string(info->name);
    printf(",\"type\":");
    json_string(type_name(info->type));
    printf(",\"state\":");
    json_string(state_name(info->state));
    printf(",\"attach\":\"%s\"", info->foreground ? "fg" : "bg");
    printf(",\"run\":\"%s\"", info->run_active ? "running" : "exited");
    printf(",\"exit_code\":%d,\"exit_reason\":", info->exit_code);
    json_string(info->exit_reason);
    printf(",\"created_ms\":%llu,\"updated_ms\":%llu", info->created_ms,
           info->updated_ms);
    printf(",\"journal_bytes\":%llu,\"runs\":%llu,\"pid\":%llu",
           info->journal_bytes, info->runs, info->pid);
    printf(",\"cwd\":");
    json_string(info->cwd);
    printf(",\"shell\":");
    json_string(info->shell);
    printf(",\"damaged\":%s}", info->damaged ? "true" : "false");
}

static void print_info_text(const rice_session_info *info)
{
    char created[32];
    char updated[32];
    char size[32];

    format_time(info->created_ms, created, sizeof(created));
    format_time(info->updated_ms, updated, sizeof(updated));
    format_size(info->journal_bytes, size, sizeof(size));
    printf("%-12s %s\n", "id:", info->id);
    printf("%-12s %s\n", "name:", info->name[0] ? info->name : "-");
    printf("%-12s %s\n", "type:", type_name(info->type));
    printf("%-12s %s\n", "state:", state_name(info->state));
    printf("%-12s %s\n", "attach:", info->foreground ? "fg" : "bg");
    printf("%-12s %s\n", "run:", info->run_active ? "running" : "exited");
    printf("%-12s %d %s\n", "exit:", info->exit_code,
           info->exit_reason[0] ? info->exit_reason : "");
    printf("%-12s %s\n", "created:", created);
    printf("%-12s %s\n", "updated:", updated);
    printf("%-12s %s\n", "cwd:", info->cwd[0] ? info->cwd : "-");
    printf("%-12s %s\n", "shell:", info->shell[0] ? info->shell : "-");
    printf("%-12s %llu\n", "pid:", info->pid);
    printf("%-12s %llu\n", "runs:", info->runs);
    printf("%-12s %s\n", "journal:", size);
    printf("%-12s %s\n", "damaged:", info->damaged ? "yes" : "no");
    printf("%-12s %s\n", "dir:", info->path);
}

static int collect_info(void *user, const rice_session_info *info)
{
    info_list *list = user;

    if (list->count == list->cap) {
        size_t cap = list->cap ? list->cap * 2 : 64;
        rice_session_info *items = realloc(list->items, cap * sizeof(*items));

        if (!items)
            return 1;
        list->items = items;
        list->cap = cap;
    }
    list->items[list->count++] = *info;
    return 0;
}

static int compare_info(const void *a, const void *b)
{
    const rice_session_info *left = a;
    const rice_session_info *right = b;

    if (left->updated_ms > right->updated_ms)
        return -1;
    if (left->updated_ms < right->updated_ms)
        return 1;
    return 0;
}

static bool matches(const rice_session_info *info, const cli_args *args)
{
    if (args->state && _stricmp(state_name(info->state), args->state) != 0)
        return false;
    if (args->type && _stricmp(type_name(info->type), args->type) != 0)
        return false;
    return true;
}

static int cmd_list(const cli_args *args)
{
    info_list list;
    size_t i;
    int rc;

    memset(&list, 0, sizeof(list));
    rc = rice_session_enumerate(collect_info, &list);
    if (rc != RICE_SESSION_OK) {
        free(list.items);
        return 1;
    }
    if (list.count > 1)
        qsort(list.items, list.count, sizeof(*list.items), compare_info);

    if (args->json) {
        bool first = true;

        printf("[");
        for (i = 0; i < list.count; i++) {
            if (!matches(&list.items[i], args))
                continue;
            if (!first)
                putchar(',');
            first = false;
            print_info_json(&list.items[i]);
        }
        printf("]\n");
    } else {
        bool any = false;

        printf("%-20s %-10s %-11s %-8s %-6s %-6s %10s\n", "NAME", "ID", "TYPE",
               "STATE", "ATTACH", "AGE", "SIZE");
        for (i = 0; i < list.count; i++) {
            rice_session_info *info = &list.items[i];
            char age[16];
            char size[16];

            if (!matches(info, args))
                continue;
            any = true;
            format_age(info->updated_ms, age, sizeof(age));
            format_size(info->journal_bytes, size, sizeof(size));
            printf("%-20.20s %-10.10s %-11.11s %-8.8s %-6.6s %-6.6s %10s\n",
                   info->name[0] ? info->name : "-", info->id,
                   type_name(info->type), state_name(info->state),
                   info->foreground ? "fg" : "bg", age, size);
        }
        if (!any)
            printf("no sessions\n");
    }
    free(list.items);
    return 0;
}

static int cmd_show(const cli_args *args)
{
    rice_session *session = NULL;
    rice_session_info info;
    int rc;

    if (args->positional_count < 1) {
        fprintf(stderr, "rice: sessions show needs a session id\n");
        return 2;
    }
    rc = rice_session_open(&session, args->positional[0], false);
    if (rc != RICE_SESSION_OK) {
        fprintf(stderr, "rice: no unique session matches '%s'\n",
                args->positional[0]);
        return 1;
    }
    rice_session_info_get(session, &info);
    if (args->json) {
        print_info_json(&info);
        printf("\n");
    } else {
        print_info_text(&info);
    }
    rice_session_close(session, 0, NULL);
    return 0;
}

static int cmd_preview(const cli_args *args)
{
    int rc;

    if (args->positional_count < 1) {
        fprintf(stderr, "rice: sessions preview needs a session id\n");
        return 2;
    }
    rc = rice_session_preview(args->positional[0], args->raw, args->text,
                              args->follow);
    if (rc != RICE_SESSION_OK) {
        fprintf(stderr, "rice: no unique session matches '%s'\n",
                args->positional[0]);
        return 1;
    }
    return 0;
}

static int cmd_rename(const cli_args *args)
{
    char name[256];
    size_t used = 0;
    int i;
    int rc;

    if (args->positional_count < 1) {
        fprintf(stderr, "rice: sessions rename needs a session id\n");
        return 2;
    }
    if (!args->clear && args->positional_count < 2) {
        fprintf(stderr, "rice: sessions rename needs a name (or --clear)\n");
        return 2;
    }
    name[0] = 0;
    for (i = 1; i < args->positional_count; i++) {
        size_t len = strlen(args->positional[i]);

        if (used && used + 1 < sizeof(name))
            name[used++] = ' ';
        if (used + len >= sizeof(name))
            len = sizeof(name) - used - 1;
        memcpy(name + used, args->positional[i], len);
        used += len;
        name[used] = 0;
    }
    rc = rice_session_rename(args->positional[0],
                             args->clear ? "" : name);
    if (rc == RICE_SESSION_BUSY) {
        fprintf(stderr, "rice: session is in use by a live rice process\n");
        return 1;
    }
    if (rc != RICE_SESSION_OK) {
        fprintf(stderr, "rice: could not rename '%s' (invalid name?)\n",
                args->positional[0]);
        return 1;
    }
    return 0;
}

static int cmd_delete(const cli_args *args)
{
    int i;
    int failed = 0;

    if (args->positional_count < 1) {
        fprintf(stderr, "rice: sessions delete needs a session id\n");
        return 2;
    }
    for (i = 0; i < args->positional_count; i++) {
        int rc = rice_session_delete(args->positional[i]);

        if (rc == RICE_SESSION_OK) {
            printf("deleted %s\n", args->positional[i]);
        } else if (rc == RICE_SESSION_BUSY) {
            fprintf(stderr, "rice: %s is in use by a live rice process\n",
                    args->positional[i]);
            failed = 1;
        } else {
            fprintf(stderr, "rice: no unique session matches '%s'\n",
                    args->positional[i]);
            failed = 1;
        }
    }
    return failed;
}

typedef struct {
    bool dry_run;
    int count;
    unsigned long long bytes;
} prune_report;

static int report_prune(void *user, const rice_session_info *info)
{
    prune_report *report = user;
    char size[32];

    format_size(info->journal_bytes, size, sizeof(size));
    printf("%s %s %s (%s)\n", report->dry_run ? "would prune" : "prune",
           info->id, info->name[0] ? info->name : "-", size);
    report->count++;
    report->bytes += info->journal_bytes;
    return 0;
}

static int cmd_prune(const cli_args *args)
{
    prune_report report;

    memset(&report, 0, sizeof(report));
    report.dry_run = args->dry_run;
    rice_session_prune(args->dry_run, args->all, args->older_ms, report_prune,
                       &report);
    if (report.count == 0)
        printf("nothing to prune\n");
    else if (args->dry_run)
        printf("would prune %d session(s)\n", report.count);
    else
        printf("pruned %d session(s)\n", report.count);
    return 0;
}

static void cli_usage(FILE *stream)
{
    fprintf(stream,
            "usage: rice sessions [command] [options]\n"
            "\n"
            "commands:\n"
            "  list                     list sessions (default)\n"
            "  show <id>                session metadata\n"
            "  preview <id>             recorded terminal output\n"
            "  rename <id> <name>       set the label (--clear removes it)\n"
            "  delete <id>...           remove sessions that are not in use\n"
            "  prune                    apply retention and size limits\n"
            "\n"
            "options:\n"
            "  --json                   machine-readable output (list, show)\n"
            "  --state <state>          filter: idle, running, exited, closed\n"
            "  --type <type>            filter: interactive, disposable\n"
            "  --raw                    preview input as well as output\n"
            "  --text                   preview with ANSI sequences stripped\n"
            "  --follow                 keep previewing while the journal grows\n"
            "  --dry-run                prune: report without deleting\n"
            "  --all                    prune: every closed session\n"
            "  --older-than <30d>       prune: override the retention age\n"
            "  -h, --help               this help\n"
            "\n"
            "<id> is a full id, a unique prefix, or @name when the label is\n"
            "unique.\n");
}

static const char *value_of(int argc, char **argv, int *index,
                            const char *flag)
{
    size_t len = strlen(flag);

    if (strncmp(argv[*index], flag, len) == 0 && argv[*index][len] == '=')
        return argv[*index] + len + 1;
    if (*index + 1 < argc) {
        (*index)++;
        return argv[*index];
    }
    fprintf(stderr, "rice: %s needs a value\n", flag);
    return NULL;
}

static unsigned long long parse_age(const char *text)
{
    char *end = NULL;
    unsigned long long value = _strtoui64(text, &end, 10);
    char suffix = 0;

    while (end && (*end == ' ' || *end == '\t'))
        end++;
    if (end && *end)
        suffix = *end;
    if (suffix == 'h' || suffix == 'H')
        return value * 60ULL * 60ULL * 1000ULL;
    if (suffix == 'm' || suffix == 'M')
        return value * 60ULL * 1000ULL;
    if (suffix == 's' || suffix == 'S')
        return value * 1000ULL;
    return value * 24ULL * 60ULL * 60ULL * 1000ULL; /* days */
}

int rice_session_cli(int argc, char **argv)
{
    cli_args args;
    const char *command = "list";
    int i;

    memset(&args, 0, sizeof(args));
    for (i = 0; i < argc; i++) {
        const char *arg = argv[i];

        if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            cli_usage(stdout);
            return 0;
        } else if (strcmp(arg, "--json") == 0) {
            args.json = true;
        } else if (strcmp(arg, "--raw") == 0) {
            args.raw = true;
        } else if (strcmp(arg, "--text") == 0) {
            args.text = true;
        } else if (strcmp(arg, "--follow") == 0) {
            args.follow = true;
        } else if (strcmp(arg, "--dry-run") == 0) {
            args.dry_run = true;
        } else if (strcmp(arg, "--all") == 0) {
            args.all = true;
        } else if (strcmp(arg, "--clear") == 0) {
            args.clear = true;
        } else if (strcmp(arg, "--state") == 0 ||
                   strncmp(arg, "--state=", 8) == 0) {
            args.state = value_of(argc, argv, &i, "--state");
            if (!args.state)
                return 2;
        } else if (strcmp(arg, "--type") == 0 ||
                   strncmp(arg, "--type=", 7) == 0) {
            args.type = value_of(argc, argv, &i, "--type");
            if (!args.type)
                return 2;
        } else if (strcmp(arg, "--older-than") == 0 ||
                   strncmp(arg, "--older-than=", 13) == 0) {
            const char *value = value_of(argc, argv, &i, "--older-than");

            if (!value)
                return 2;
            args.older_ms = parse_age(value);
        } else if (arg[0] == '-') {
            fprintf(stderr, "rice: unknown option '%s'\n", arg);
            return 2;
        } else if (args.positional_count < POS_MAX) {
            args.positional[args.positional_count++] = arg;
        }
    }
    if (args.positional_count > 0) {
        command = args.positional[0];
        memmove(&args.positional[0], &args.positional[1],
                (size_t)(args.positional_count - 1) * sizeof(args.positional[0]));
        args.positional_count--;
    }

    if (strcmp(command, "list") == 0 || strcmp(command, "ls") == 0)
        return cmd_list(&args);
    if (strcmp(command, "show") == 0 || strcmp(command, "info") == 0)
        return cmd_show(&args);
    if (strcmp(command, "preview") == 0)
        return cmd_preview(&args);
    if (strcmp(command, "rename") == 0)
        return cmd_rename(&args);
    if (strcmp(command, "delete") == 0 || strcmp(command, "rm") == 0)
        return cmd_delete(&args);
    if (strcmp(command, "prune") == 0 || strcmp(command, "clean") == 0)
        return cmd_prune(&args);
    if (strcmp(command, "help") == 0) {
        cli_usage(stdout);
        return 0;
    }
    fprintf(stderr, "rice: unknown sessions command '%s'\n", command);
    cli_usage(stderr);
    return 2;
}
