/* Session store harness: journal roundtrip, torn-tail recovery, orphan
 * reconciliation, locking, naming, deletion and pruning.
 *
 * Build with src/session_win32.c (see scripts/check.ps1).
 */

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define WIN32_LEAN_AND_MEAN

#include "rice/session.h"

#include <windows.h>
#include <io.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
static wchar_t temp_root[1024];

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);            \
            failures++;                                                      \
        }                                                                    \
    } while (0)

static void use_root(int index)
{
    wchar_t path[1024];

    _snwprintf(path, RICE_ARRAY_LEN(path), L"%s\\%d", temp_root, index);
    SetEnvironmentVariableW(L"RICE_SESSION_DIR", path);
    SetEnvironmentVariableW(L"LOCALAPPDATA", temp_root);
}

static void remove_tree(const wchar_t *path)
{
    wchar_t pattern[1200];
    WIN32_FIND_DATAW data;
    HANDLE find;

    _snwprintf(pattern, RICE_ARRAY_LEN(pattern), L"%s\\*", path);
    find = FindFirstFileW(pattern, &data);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            wchar_t child[1200];

            if (wcscmp(data.cFileName, L".") == 0 ||
                wcscmp(data.cFileName, L"..") == 0)
                continue;
            _snwprintf(child, RICE_ARRAY_LEN(child), L"%s\\%s", path,
                       data.cFileName);
            if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                remove_tree(child);
            else
                DeleteFileW(child);
        } while (FindNextFileW(find, &data));
        FindClose(find);
    }
    RemoveDirectoryW(path);
}

typedef struct {
    int outputs;
    int inputs;
    char output[8192];
    size_t output_len;
} collector;

static void collect(void *user, rice_event_type type, const void *data,
                    size_t len, unsigned long long ts)
{
    collector *c = user;

    (void)ts;
    if (type == RICE_EVENT_OUTPUT) {
        c->outputs++;
        if (c->output_len + len < sizeof(c->output)) {
            memcpy(c->output + c->output_len, data, len);
            c->output_len += len;
            c->output[c->output_len] = 0;
        }
    } else if (type == RICE_EVENT_INPUT) {
        c->inputs++;
    }
}

typedef struct {
    const char *id;
    rice_session_info found;
    int count;
} lookup;

static int lookup_visit(void *user, const rice_session_info *info)
{
    lookup *state = user;

    if (strcmp(info->id, state->id) == 0) {
        state->found = *info;
        state->count++;
    }
    return 0;
}

static int find_info(const char *id, rice_session_info *out)
{
    lookup state;

    memset(&state, 0, sizeof(state));
    state.id = id;
    rice_session_enumerate(lookup_visit, &state);
    if (state.count == 1 && out)
        *out = state.found;
    return state.count;
}

static int count_visit(void *user, const rice_session_info *info)
{
    (void)info;
    (*(int *)user)++;
    return 0;
}

static int total_sessions(void)
{
    int count = 0;

    rice_session_enumerate(count_visit, &count);
    return count;
}

static void patch_meta(const char *dir, const char *from, const char *to)
{
    char path[1200];
    char buffer[8192];
    FILE *file;
    size_t got;
    char *hit;

    snprintf(path, sizeof(path), "%s\\meta", dir);
    file = fopen(path, "rb");
    if (!file) {
        CHECK(0);
        return;
    }
    got = fread(buffer, 1, sizeof(buffer) - 1, file);
    fclose(file);
    buffer[got] = 0;
    hit = strstr(buffer, from);
    if (!hit) {
        CHECK(0);
        return;
    }
    memmove(hit + strlen(to), hit + strlen(from),
            strlen(hit + strlen(from)) + 1);
    memcpy(hit, to, strlen(to));
    file = fopen(path, "wb");
    if (!file) {
        CHECK(0);
        return;
    }
    fwrite(buffer, 1, strlen(buffer), file);
    fclose(file);
}

static void append_garbage(const char *dir, size_t bytes)
{
    char path[1200];
    char junk[16];
    FILE *file;

    snprintf(path, sizeof(path), "%s\\journal", dir);
    memset(junk, 0x41, sizeof(junk));
    file = fopen(path, "ab");
    if (!file) {
        CHECK(0);
        return;
    }
    fwrite(junk, 1, bytes, file);
    fclose(file);
}

static unsigned long long journal_size(const char *dir)
{
    char path[1200];
    FILE *file;
    long long size;

    snprintf(path, sizeof(path), "%s\\journal", dir);
    file = fopen(path, "rb");
    if (!file)
        return 0;
    _fseeki64(file, 0, SEEK_END);
    size = _ftelli64(file);
    fclose(file);
    return (unsigned long long)size;
}

static void corrupt_payload(const char *dir, unsigned long long offset)
{
    char path[1200];
    FILE *file;
    int byte;

    snprintf(path, sizeof(path), "%s\\journal", dir);
    file = fopen(path, "r+b");
    if (!file) {
        CHECK(0);
        return;
    }
    _fseeki64(file, (long long)offset, SEEK_SET);
    byte = fgetc(file);
    _fseeki64(file, (long long)offset, SEEK_SET);
    fputc(byte ^ 0x5A, file);
    fclose(file);
}

static void test_roundtrip(void)
{
    rice_session *session = NULL;
    rice_session_options options;
    char id[32];
    collector c;
    rice_session_info info;

    use_root(0);
    memset(&options, 0, sizeof(options));
    options.type = RICE_SESSION_INTERACTIVE;
    options.name = "unit test";
    options.command = "echo hi";
    options.journal = true;

    CHECK(rice_session_create(&session, &options) == RICE_SESSION_OK);
    CHECK(session != NULL);
    if (!session)
        return;
    snprintf(id, sizeof(id), "%s", rice_session_id(session));
    CHECK(strlen(id) == 26);
    CHECK(rice_session_event(session, RICE_EVENT_OUTPUT, "hello", 5) ==
          RICE_SESSION_OK);
    CHECK(rice_session_event(session, RICE_EVENT_INPUT, "world", 5) ==
          RICE_SESSION_OK);
    rice_session_close(session, 0, "normal");

    CHECK(find_info(id, &info) == 1);
    CHECK(strcmp(info.name, "unit test") == 0);
    CHECK(info.state == RICE_SESSION_EXITED);
    CHECK(!info.run_active);
    CHECK(info.exit_code == 0);

    CHECK(rice_session_open(&session, id, false) == RICE_SESSION_OK);
    if (!session)
        return;
    memset(&c, 0, sizeof(c));
    CHECK(rice_session_replay(session, collect, &c) == RICE_SESSION_OK);
    CHECK(c.outputs == 1);
    CHECK(c.inputs == 1);
    CHECK(strcmp(c.output, "hello") == 0);
    rice_session_close(session, 0, NULL);
}

static void test_torn_tail(void)
{
    rice_session *session = NULL;
    rice_session_options options;
    char id[32];
    collector c;
    rice_session_info info;
    unsigned long long before;

    use_root(1);
    memset(&options, 0, sizeof(options));
    options.type = RICE_SESSION_DISPOSABLE;
    options.journal = true;
    CHECK(rice_session_create(&session, &options) == RICE_SESSION_OK);
    if (!session)
        return;
    snprintf(id, sizeof(id), "%s", rice_session_id(session));
    CHECK(rice_session_event(session, RICE_EVENT_OUTPUT, "abc", 3) ==
          RICE_SESSION_OK);
    rice_session_close(session, 0, "normal");
    CHECK(find_info(id, &info) == 1);
    before = journal_size(info.path);
    append_garbage(info.path, 10);

    CHECK(rice_session_open(&session, id, true) == RICE_SESSION_OK);
    if (!session)
        return;
    CHECK(journal_size(info.path) == before);
    CHECK(rice_session_event(session, RICE_EVENT_OUTPUT, "def", 3) ==
          RICE_SESSION_OK);
    rice_session_close(session, 0, "normal");

    CHECK(rice_session_open(&session, id, false) == RICE_SESSION_OK);
    if (!session)
        return;
    memset(&c, 0, sizeof(c));
    CHECK(rice_session_replay(session, collect, &c) == RICE_SESSION_OK);
    CHECK(strcmp(c.output, "abcdef") == 0);
    rice_session_close(session, 0, NULL);
}

static void test_orphan(void)
{
    rice_session *session = NULL;
    rice_session_options options;
    char id[32];
    rice_session_info info;

    use_root(2);
    memset(&options, 0, sizeof(options));
    options.type = RICE_SESSION_INTERACTIVE;
    CHECK(rice_session_create(&session, &options) == RICE_SESSION_OK);
    if (!session)
        return;
    snprintf(id, sizeof(id), "%s", rice_session_id(session));
    rice_session_close(session, 0, "normal");
    CHECK(find_info(id, &info) == 1);
    patch_meta(info.path, "state=exited", "state=running");
    patch_meta(info.path, "run=exited", "run=running");

    CHECK(rice_session_open(&session, id, true) == RICE_SESSION_OK);
    if (!session)
        return;
    CHECK(rice_session_info_get(session, &info) == RICE_SESSION_OK);
    CHECK(!info.run_active);
    CHECK(strcmp(info.exit_reason, "orphaned") == 0);
    CHECK(info.state == RICE_SESSION_EXITED);
    rice_session_close(session, 0, "normal");

    CHECK(rice_session_open(&session, id, false) == RICE_SESSION_OK);
    if (session) {
        rice_session_info again;

        CHECK(rice_session_info_get(session, &again) == RICE_SESSION_OK);
        CHECK(!again.run_active);
        CHECK(strcmp(again.exit_reason, "orphaned") == 0);
        rice_session_close(session, 0, NULL);
    }
}

static void patch_journal_offset(const char *dir, unsigned long long offset)
{
    char path[1200];
    char buffer[8192];
    char replacement[64];
    FILE *file;
    size_t got;
    char *hit;
    char *end;

    snprintf(path, sizeof(path), "%s\\meta", dir);
    file = fopen(path, "rb");
    if (!file) {
        CHECK(0);
        return;
    }
    got = fread(buffer, 1, sizeof(buffer) - 1, file);
    fclose(file);
    buffer[got] = 0;
    hit = strstr(buffer, "journal_offset=");
    if (!hit) {
        CHECK(0);
        return;
    }
    hit += strlen("journal_offset=");
    end = strchr(hit, '\n');
    if (!end) {
        CHECK(0);
        return;
    }
    snprintf(replacement, sizeof(replacement), "%llu", offset);
    memmove(hit + strlen(replacement), end, strlen(end) + 1);
    memcpy(hit, replacement, strlen(replacement));
    file = fopen(path, "wb");
    if (!file) {
        CHECK(0);
        return;
    }
    fwrite(buffer, 1, strlen(buffer), file);
    fclose(file);
}

static void test_corrupt_record(void)
{
    rice_session *writer = NULL;
    rice_session *reader = NULL;
    rice_session_options options;
    char id[32];
    rice_session_info info;
    unsigned long long record_start;

    use_root(3);
    memset(&options, 0, sizeof(options));
    options.journal = true;
    CHECK(rice_session_create(&writer, &options) == RICE_SESSION_OK);
    if (!writer)
        return;
    snprintf(id, sizeof(id), "%s", rice_session_id(writer));
    CHECK(find_info(id, &info) == 1);
    /* The output record is written at the current end of the journal,
     * after the meta and run-start records the snapshot points past. */
    record_start = info.journal_offset;
    CHECK(rice_session_event(writer, RICE_EVENT_OUTPUT, "abcdef", 6) ==
          RICE_SESSION_OK);
    corrupt_payload(info.path, record_start + 28 + 1);

    /* A read-only open is allowed while the writer owns the session. */
    CHECK(rice_session_open(&reader, id, false) == RICE_SESSION_OK);
    if (reader) {
        collector c;

        memset(&c, 0, sizeof(c));
        CHECK(rice_session_replay(reader, collect, &c) == RICE_SESSION_ERR);
        CHECK(rice_session_info_get(reader, &info) == RICE_SESSION_OK);
        CHECK(info.damaged);
        rice_session_close(reader, 0, NULL);
    }
    rice_session_close(writer, 0, "normal");
    /* Rewind the snapshot to the corrupted record: a write open must
     * refuse rather than append behind a broken journal. */
    patch_journal_offset(info.path, record_start);
    CHECK(rice_session_open(&reader, id, true) == RICE_SESSION_ERR);
    CHECK(reader == NULL);
    if (reader)
        rice_session_close(reader, 0, "normal");
    CHECK(rice_session_delete(id) == RICE_SESSION_OK);
}

static void test_lock(void)
{
    rice_session *writer = NULL;
    rice_session *reader = NULL;
    rice_session_options options;
    char id[32];

    use_root(4);
    memset(&options, 0, sizeof(options));
    CHECK(rice_session_create(&writer, &options) == RICE_SESSION_OK);
    if (!writer)
        return;
    snprintf(id, sizeof(id), "%s", rice_session_id(writer));
    CHECK(rice_session_open(&reader, id, true) == RICE_SESSION_BUSY);
    CHECK(reader == NULL);
    CHECK(rice_session_open(&reader, id, false) == RICE_SESSION_OK);
    if (reader)
        rice_session_close(reader, 0, NULL);
    CHECK(rice_session_delete(id) == RICE_SESSION_BUSY);
    rice_session_close(writer, 0, "normal");
    CHECK(rice_session_open(&writer, id, true) == RICE_SESSION_OK);
    if (writer)
        rice_session_close(writer, 0, "normal");
}

static void test_name_and_delete(void)
{
    rice_session *session = NULL;
    rice_session_options options;
    char id[32];
    rice_session_info info;
    char resolved[32];

    use_root(5);
    memset(&options, 0, sizeof(options));
    CHECK(rice_session_create(&session, &options) == RICE_SESSION_OK);
    if (!session)
        return;
    snprintf(id, sizeof(id), "%s", rice_session_id(session));
    CHECK(rice_session_set_name(session, "first") == RICE_SESSION_OK);
    CHECK(rice_session_rename(id, "second") == RICE_SESSION_OK);
    CHECK(find_info(id, &info) == 1);
    CHECK(strcmp(info.name, "second") == 0);
    CHECK(rice_session_find("@second", resolved, sizeof(resolved)) ==
          RICE_SESSION_OK);
    CHECK(strcmp(resolved, id) == 0);
    CHECK(rice_session_rename(id, "") == RICE_SESSION_OK);
    CHECK(find_info(id, &info) == 1);
    CHECK(info.name[0] == 0);

    rice_session_close(session, 0, "normal");
    CHECK(rice_session_delete(id) == RICE_SESSION_OK);
    CHECK(find_info(id, NULL) == 0);
}

static void test_prune(void)
{
    int i;

    use_root(6);
    for (i = 0; i < 3; i++) {
        rice_session *session = NULL;
        rice_session_options options;

        memset(&options, 0, sizeof(options));
        CHECK(rice_session_create(&session, &options) == RICE_SESSION_OK);
        if (session)
            rice_session_close(session, 0, "normal");
    }
    CHECK(total_sessions() == 3);
    CHECK(rice_session_prune(true, true, 0, NULL, NULL) == RICE_SESSION_OK);
    CHECK(total_sessions() == 3);
    CHECK(rice_session_prune(false, true, 0, NULL, NULL) == RICE_SESSION_OK);
    CHECK(total_sessions() == 0);
}

int main(void)
{
    wchar_t temp[1024];

    GetTempPathW(RICE_ARRAY_LEN(temp), temp);
    _snwprintf(temp_root, RICE_ARRAY_LEN(temp_root), L"%srice-session-test-%lu",
               temp, (unsigned long)GetCurrentProcessId());
    CreateDirectoryW(temp_root, NULL);

    test_roundtrip();
    test_torn_tail();
    test_orphan();
    test_corrupt_record();
    test_lock();
    test_name_and_delete();
    test_prune();

    remove_tree(temp_root);
    if (failures) {
        printf("%d session check(s) failed\n", failures);
        return 1;
    }
    printf("session harness: all checks passed\n");
    return 0;
}
