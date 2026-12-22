/* Session store: file-backed sessions with an append-only journal,
 * an atomic metadata snapshot and an OS-level writer lock.
 *
 * Directory layout under %LOCALAPPDATA%\rice\sessions\<id>:
 *   meta     text snapshot, replaced atomically (temp + MoveFileExW)
 *   journal  file header + records, append-only
 *   lock     LockFileEx exclusive, held for the writer's lifetime
 *   name     optional label, replaced atomically without the lock
 *
 * Journal record (little endian):
 *   u32 payload_len
 *   u16 type
 *   u16 flags
 *   u64 seq
 *   u64 timestamp_ms
 *   u32 crc32          over the first 24 header bytes and the payload
 *   payload
 *
 * Recovery only ever truncates an incomplete trailing record. A record
 * that is fully present but fails its checksum marks the journal damaged
 * and is left untouched.
 */

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define WIN32_LEAN_AND_MEAN

#include "rice/session.h"

#include <windows.h>
#include <objbase.h>
#include <shlobj.h>

#include <io.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wchar.h>

#define JOURNAL_MAGIC "RICEJNL1"
#define JOURNAL_VERSION 1u
#define JOURNAL_HEADER 12u
#define RECORD_HEADER 28u
#define JOURNAL_MAX_RECORD (16u * 1024u * 1024u)
#define NAME_MAX_BYTES 64u

struct rice_session {
    char id[32];
    wchar_t dir[1200];
    HANDLE lock;
    FILE *journal;
    bool write;
    bool journal_enabled;
    bool truncated;
    bool damaged;
    bool cs_ready;
    CRITICAL_SECTION cs;
    unsigned long long seq;
    unsigned long long journal_offset;
    unsigned long long max_session;
    rice_session_info info;
};

/* ---------------------------------------------------------------- */
/* small helpers                                                     */
/* ---------------------------------------------------------------- */

static unsigned long long now_ms(void)
{
    FILETIME ft;
    ULARGE_INTEGER value;

    GetSystemTimeAsFileTime(&ft);
    value.LowPart = ft.dwLowDateTime;
    value.HighPart = ft.dwHighDateTime;
    return (value.QuadPart - 116444736000000000ULL) / 10000ULL;
}

static void str_copy(char *dst, size_t cap, const char *src)
{
    size_t len;

    if (!cap)
        return;
    if (!src)
        src = "";
    len = strlen(src);
    if (len >= cap)
        len = cap - 1;
    memcpy(dst, src, len);
    dst[len] = 0;
}

static bool narrow_to_wide(const char *src, wchar_t *dst, size_t cap)
{
    int n;

    if (!cap)
        return false;
    n = MultiByteToWideChar(CP_UTF8, 0, src, -1, dst, (int)cap);
    if (n <= 0) {
        dst[0] = 0;
        return false;
    }
    return true;
}

static bool wide_to_narrow(const wchar_t *src, char *dst, size_t cap)
{
    int n;

    if (!cap)
        return false;
    n = WideCharToMultiByte(CP_UTF8, 0, src, -1, dst, (int)cap, NULL, NULL);
    if (n <= 0) {
        dst[0] = 0;
        return false;
    }
    return true;
}

static void path_join(wchar_t *out, size_t cap, const wchar_t *dir,
                      const wchar_t *name)
{
    _snwprintf(out, cap, L"%s\\%s", dir, name);
    out[cap - 1] = 0;
}

static bool dir_exists(const wchar_t *path)
{
    DWORD attrs = GetFileAttributesW(path);

    return attrs != INVALID_FILE_ATTRIBUTES &&
           (attrs & FILE_ATTRIBUTE_DIRECTORY);
}

static unsigned long long file_size(const wchar_t *path)
{
    WIN32_FILE_ATTRIBUTE_DATA data;

    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &data))
        return 0;
    return ((unsigned long long)data.nFileSizeHigh << 32) |
           (unsigned long long)data.nFileSizeLow;
}

static bool session_root(wchar_t *out, size_t cap)
{
    wchar_t base[900];
    DWORD got;

    got = GetEnvironmentVariableW(L"RICE_SESSION_DIR", base,
                                  (DWORD)RICE_ARRAY_LEN(base));
    if (got > 0 && got < RICE_ARRAY_LEN(base)) {
        _snwprintf(out, cap, L"%s", base);
        out[cap - 1] = 0;
        return true;
    }
    got = GetEnvironmentVariableW(L"LOCALAPPDATA", base,
                                  (DWORD)RICE_ARRAY_LEN(base));
    if (got == 0 || got >= RICE_ARRAY_LEN(base))
        return false;
    _snwprintf(out, cap, L"%s\\rice\\sessions", base);
    out[cap - 1] = 0;
    return true;
}

static bool config_dir(wchar_t *out, size_t cap)
{
    wchar_t base[900];
    DWORD got = GetEnvironmentVariableW(L"LOCALAPPDATA", base,
                                        (DWORD)RICE_ARRAY_LEN(base));

    if (got == 0 || got >= RICE_ARRAY_LEN(base))
        return false;
    _snwprintf(out, cap, L"%s\\rice\\config", base);
    out[cap - 1] = 0;
    return true;
}

static bool session_dir(const char *id, wchar_t *out, size_t cap)
{
    wchar_t root[1024];
    wchar_t wide_id[64];

    if (!session_root(root, RICE_ARRAY_LEN(root)))
        return false;
    if (!narrow_to_wide(id, wide_id, RICE_ARRAY_LEN(wide_id)))
        return false;
    path_join(out, cap, root, wide_id);
    return true;
}

static void remove_tree(const wchar_t *path)
{
    wchar_t pattern[1200];
    WIN32_FIND_DATAW data;
    HANDLE find;

    path_join(pattern, RICE_ARRAY_LEN(pattern), path, L"*");
    find = FindFirstFileW(pattern, &data);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            wchar_t child[1200];

            if (wcscmp(data.cFileName, L".") == 0 ||
                wcscmp(data.cFileName, L"..") == 0)
                continue;
            path_join(child, RICE_ARRAY_LEN(child), path, data.cFileName);
            if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                remove_tree(child);
            else
                DeleteFileW(child);
        } while (FindNextFileW(find, &data));
        FindClose(find);
    }
    RemoveDirectoryW(path);
}

/* ---------------------------------------------------------------- */
/* endian + crc                                                      */
/* ---------------------------------------------------------------- */

static void put_u16(unsigned char *p, uint16_t value)
{
    p[0] = (unsigned char)(value & 0xFF);
    p[1] = (unsigned char)((value >> 8) & 0xFF);
}

static void put_u32(unsigned char *p, uint32_t value)
{
    p[0] = (unsigned char)(value & 0xFF);
    p[1] = (unsigned char)((value >> 8) & 0xFF);
    p[2] = (unsigned char)((value >> 16) & 0xFF);
    p[3] = (unsigned char)((value >> 24) & 0xFF);
}

static void put_u64(unsigned char *p, uint64_t value)
{
    int i;

    for (i = 0; i < 8; i++)
        p[i] = (unsigned char)((value >> (8 * i)) & 0xFF);
}

static uint16_t get_u16(const unsigned char *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t get_u32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t get_u64(const unsigned char *p)
{
    uint64_t value = 0;
    int i;

    for (i = 7; i >= 0; i--)
        value = (value << 8) | p[i];
    return value;
}

static uint32_t crc32_update(uint32_t crc, const void *data, size_t len)
{
    const unsigned char *bytes = data;
    size_t i;
    int bit;

    crc = ~crc;
    for (i = 0; i < len; i++) {
        crc ^= bytes[i];
        for (bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

/* ---------------------------------------------------------------- */
/* journal                                                           */
/* ---------------------------------------------------------------- */

typedef struct {
    unsigned long long good;
    unsigned long long max_seq;
    bool saw_record;
    bool torn;
    bool damaged;
} scan_result;

static bool journal_write_header(FILE *file)
{
    unsigned char header[JOURNAL_HEADER];

    memcpy(header, JOURNAL_MAGIC, 8);
    put_u32(header + 8, JOURNAL_VERSION);
    if (fwrite(header, 1, sizeof(header), file) != sizeof(header))
        return false;
    fflush(file);
    return true;
}

/* Reads the file header. Returns false when it is missing or invalid. */
static bool journal_read_header(FILE *file)
{
    unsigned char header[JOURNAL_HEADER];

    if (_fseeki64(file, 0, SEEK_SET) != 0)
        return false;
    if (fread(header, 1, sizeof(header), file) != sizeof(header))
        return false;
    if (memcmp(header, JOURNAL_MAGIC, 8) != 0)
        return false;
    return get_u32(header + 8) == JOURNAL_VERSION;
}

/* Walks records from `start`. On an incomplete trailing record `torn` is
 * set and `good` points at the last complete record. On a checksum or
 * framing error `damaged` is set and nothing is truncated by the caller. */
static void journal_scan(FILE *file, unsigned long long start,
                         rice_session_record_fn fn, void *user,
                         scan_result *result)
{
    unsigned char head[RECORD_HEADER];
    unsigned long long pos = start;

    memset(result, 0, sizeof(*result));
    result->good = start;

    for (;;) {
        size_t got;
        uint32_t len;
        uint16_t type;
        uint64_t seq;
        uint64_t ts;
        uint32_t crc;
        unsigned char *payload = NULL;
        uint32_t want;

        if (_fseeki64(file, (long long)pos, SEEK_SET) != 0) {
            result->torn = true;
            return;
        }
        got = fread(head, 1, RECORD_HEADER, file);
        if (got == 0)
            return;
        if (got != RECORD_HEADER) {
            result->torn = true;
            return;
        }
        len = get_u32(head);
        type = get_u16(head + 4);
        seq = get_u64(head + 8);
        ts = get_u64(head + 16);
        crc = get_u32(head + 24);
        if (len > JOURNAL_MAX_RECORD) {
            result->damaged = true;
            return;
        }
        if (len) {
            payload = malloc(len);
            if (!payload) {
                result->torn = true;
                return;
            }
            if (fread(payload, 1, len, file) != len) {
                free(payload);
                result->torn = true;
                return;
            }
        }
        want = crc32_update(0, head, 24);
        want = crc32_update(want, payload, len);
        if (want != crc) {
            free(payload);
            result->damaged = true;
            return;
        }
        if (fn)
            fn(user, (rice_event_type)type, payload, len, ts);
        free(payload);
        if (!result->saw_record || seq > result->max_seq)
            result->max_seq = seq;
        result->saw_record = true;
        pos += RECORD_HEADER + len;
        result->good = pos;
    }
}

static void journal_truncate(FILE *file, unsigned long long size)
{
    fflush(file);
    _chsize_s(_fileno(file), (__int64)size);
    _fseeki64(file, (long long)size, SEEK_SET);
}

static int journal_append(rice_session *session, rice_event_type type,
                          const void *data, size_t len)
{
    unsigned char head[RECORD_HEADER];
    uint32_t crc;

    if (len > UINT32_MAX)
        return RICE_SESSION_ERR;
    put_u32(head, (uint32_t)len);
    put_u16(head + 4, (uint16_t)type);
    put_u16(head + 6, 0);
    put_u64(head + 8, session->seq);
    put_u64(head + 16, now_ms());
    crc = crc32_update(0, head, 24);
    if (len)
        crc = crc32_update(crc, data, len);
    put_u32(head + 24, crc);

    if (fwrite(head, 1, RECORD_HEADER, session->journal) != RECORD_HEADER)
        return RICE_SESSION_ERR;
    if (len && fwrite(data, 1, len, session->journal) != len)
        return RICE_SESSION_ERR;
    fflush(session->journal);
    session->seq++;
    session->journal_offset += RECORD_HEADER + len;
    session->info.journal_bytes = session->journal_offset;
    return RICE_SESSION_OK;
}

/* ---------------------------------------------------------------- */
/* metadata snapshot                                                 */
/* ---------------------------------------------------------------- */

static void info_defaults(rice_session_info *info)
{
    memset(info, 0, sizeof(*info));
    info->type = RICE_SESSION_INTERACTIVE;
    info->state = RICE_SESSION_RUNNING;
    info->foreground = true;
    info->run_active = true;
    info->journal_enabled = true;
}

static void meta_apply(rice_session_info *info, const char *key,
                       const char *value)
{
    if (strcmp(key, "id") == 0) {
        str_copy(info->id, sizeof(info->id), value);
    } else if (strcmp(key, "type") == 0) {
        info->type = strcmp(value, "disposable") == 0
                         ? RICE_SESSION_DISPOSABLE
                         : RICE_SESSION_INTERACTIVE;
    } else if (strcmp(key, "state") == 0) {
        if (strcmp(value, "idle") == 0)
            info->state = RICE_SESSION_IDLE;
        else if (strcmp(value, "running") == 0)
            info->state = RICE_SESSION_RUNNING;
        else if (strcmp(value, "exited") == 0)
            info->state = RICE_SESSION_EXITED;
        else
            info->state = RICE_SESSION_CLOSED;
    } else if (strcmp(key, "attach") == 0) {
        info->foreground = strcmp(value, "bg") != 0;
    } else if (strcmp(key, "run") == 0) {
        info->run_active = strcmp(value, "running") == 0;
    } else if (strcmp(key, "exit_code") == 0) {
        info->exit_code = atoi(value);
    } else if (strcmp(key, "exit_reason") == 0) {
        str_copy(info->exit_reason, sizeof(info->exit_reason), value);
    } else if (strcmp(key, "created_ms") == 0) {
        info->created_ms = _strtoui64(value, NULL, 10);
    } else if (strcmp(key, "updated_ms") == 0) {
        info->updated_ms = _strtoui64(value, NULL, 10);
    } else if (strcmp(key, "journal_offset") == 0) {
        info->journal_offset = _strtoui64(value, NULL, 10);
    } else if (strcmp(key, "seq") == 0) {
        info->seq = _strtoui64(value, NULL, 10);
    } else if (strcmp(key, "runs") == 0) {
        info->runs = _strtoui64(value, NULL, 10);
    } else if (strcmp(key, "pid") == 0) {
        info->pid = _strtoui64(value, NULL, 10);
    } else if (strcmp(key, "cols") == 0) {
        info->cols = atoi(value);
    } else if (strcmp(key, "rows") == 0) {
        info->rows = atoi(value);
    } else if (strcmp(key, "max_session") == 0) {
        info->max_session = _strtoui64(value, NULL, 10);
    } else if (strcmp(key, "journal") == 0) {
        info->journal_enabled = atoi(value) != 0;
    } else if (strcmp(key, "shell") == 0) {
        str_copy(info->shell, sizeof(info->shell), value);
    } else if (strcmp(key, "cwd") == 0) {
        str_copy(info->cwd, sizeof(info->cwd), value);
    }
}

static bool meta_load(const wchar_t *dir, rice_session_info *info)
{
    wchar_t path[1200];
    FILE *file;
    char line[4096];
    bool any = false;

    path_join(path, RICE_ARRAY_LEN(path), dir, L"meta");
    file = _wfopen(path, L"rb");
    if (!file)
        return false;
    while (fgets(line, sizeof(line), file)) {
        char *eq;
        size_t len = strlen(line);

        while (len && (line[len - 1] == '\n' || line[len - 1] == '\r'))
            line[--len] = 0;
        eq = strchr(line, '=');
        if (!eq)
            continue;
        *eq = 0;
        meta_apply(info, line, eq + 1);
        any = true;
    }
    fclose(file);
    return any;
}

static bool meta_save(const wchar_t *dir, const rice_session_info *info)
{
    wchar_t path[1200];
    wchar_t temp[1200];
    FILE *file;
    char reason[64];
    int ok;

    path_join(path, RICE_ARRAY_LEN(path), dir, L"meta");
    _snwprintf(temp, RICE_ARRAY_LEN(temp), L"%s.%lu.tmp", path,
               (unsigned long)GetCurrentProcessId());
    file = _wfopen(temp, L"wb");
    if (!file)
        return false;
    str_copy(reason, sizeof(reason), info->exit_reason);
    fprintf(file,
            "version=1\n"
            "id=%s\n"
            "type=%s\n"
            "state=%s\n"
            "attach=%s\n"
            "run=%s\n"
            "exit_code=%d\n"
            "exit_reason=%s\n"
            "created_ms=%llu\n"
            "updated_ms=%llu\n"
            "journal_offset=%llu\n"
            "seq=%llu\n"
            "runs=%llu\n"
            "pid=%llu\n"
            "cols=%d\n"
            "rows=%d\n"
            "max_session=%llu\n"
            "journal=%d\n"
            "shell=%s\n"
            "cwd=%s\n",
            info->id,
            info->type == RICE_SESSION_DISPOSABLE ? "disposable" : "interactive",
            info->state == RICE_SESSION_IDLE     ? "idle"
            : info->state == RICE_SESSION_RUNNING ? "running"
            : info->state == RICE_SESSION_EXITED  ? "exited"
                                                  : "closed",
            info->foreground ? "fg" : "bg",
            info->run_active ? "running" : "exited",
            info->exit_code, reason,
            info->created_ms, info->updated_ms, info->journal_offset,
            info->seq, info->runs, info->pid, info->cols, info->rows,
            info->max_session, info->journal_enabled ? 1 : 0,
            info->shell, info->cwd);
    fflush(file);
    _commit(_fileno(file));
    ok = fclose(file);
    if (ok != 0 || !MoveFileExW(temp, path, MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(temp);
        return false;
    }
    return true;
}

/* ---------------------------------------------------------------- */
/* lock                                                              */
/* ---------------------------------------------------------------- */

static HANDLE lock_acquire(const wchar_t *dir)
{
    wchar_t path[1200];
    HANDLE file;
    OVERLAPPED ov;

    path_join(path, RICE_ARRAY_LEN(path), dir, L"lock");
    file = CreateFileW(path, GENERIC_READ | GENERIC_WRITE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS,
                       FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE)
        return INVALID_HANDLE_VALUE;
    memset(&ov, 0, sizeof(ov));
    if (!LockFileEx(file, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                    0, MAXDWORD, MAXDWORD, &ov)) {
        CloseHandle(file);
        return INVALID_HANDLE_VALUE;
    }
    return file;
}

static void lock_release(HANDLE lock)
{
    OVERLAPPED ov;

    if (lock == INVALID_HANDLE_VALUE || !lock)
        return;
    memset(&ov, 0, sizeof(ov));
    UnlockFileEx(lock, 0, MAXDWORD, MAXDWORD, &ov);
    CloseHandle(lock);
}

/* ---------------------------------------------------------------- */
/* ids and names                                                     */
/* ---------------------------------------------------------------- */

static const char ulid_alphabet[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";

static void base32_encode(const unsigned char *bytes, size_t nbytes, char *out,
                          size_t nchars)
{
    uint32_t buffer = 0;
    int bits = 0;
    size_t i;
    size_t oi = 0;

    for (i = 0; i < nbytes; i++) {
        buffer = (buffer << 8) | bytes[i];
        bits += 8;
        while (bits >= 5 && oi < nchars) {
            out[oi++] = ulid_alphabet[(buffer >> (bits - 5)) & 31];
            bits -= 5;
        }
    }
    if (bits > 0 && oi < nchars)
        out[oi++] = ulid_alphabet[(buffer << (5 - bits)) & 31];
    while (oi < nchars)
        out[oi++] = '0';
}

static void make_id(char out[32])
{
    unsigned char stamp[6];
    unsigned char random[10];
    unsigned long long ms = now_ms();
    GUID guid;
    int i;

    for (i = 5; i >= 0; i--) {
        stamp[i] = (unsigned char)(ms & 0xFF);
        ms >>= 8;
    }
    if (CoCreateGuid(&guid) == S_OK) {
        memcpy(random, &guid, sizeof(random));
    } else {
        unsigned long long mix = now_ms() ^ ((unsigned long long)GetCurrentProcessId() << 32);

        for (i = 0; i < (int)sizeof(random); i++) {
            mix = mix * 6364136223846793005ULL + 1442695040888963407ULL;
            random[i] = (unsigned char)(mix >> 33);
        }
    }
    base32_encode(stamp, sizeof(stamp), out, 10);
    base32_encode(random, sizeof(random), out + 10, 16);
    out[26] = 0;
}

static bool name_path(const wchar_t *dir, wchar_t *out, size_t cap)
{
    path_join(out, cap, dir, L"name");
    return true;
}

static bool name_read(const wchar_t *dir, char *out, size_t cap)
{
    wchar_t path[1200];
    FILE *file;
    size_t got;

    out[0] = 0;
    name_path(dir, path, RICE_ARRAY_LEN(path));
    file = _wfopen(path, L"rb");
    if (!file)
        return false;
    got = fread(out, 1, cap - 1, file);
    fclose(file);
    out[got] = 0;
    while (got && (out[got - 1] == '\n' || out[got - 1] == '\r'))
        out[--got] = 0;
    return got > 0;
}

static bool name_valid(const char *name)
{
    size_t len = strlen(name);
    size_t i;

    if (len > NAME_MAX_BYTES)
        return false;
    for (i = 0; i < len; i++) {
        unsigned char byte = (unsigned char)name[i];

        if (byte < 0x20 || byte == 0x7F)
            return false;
    }
    return true;
}

static int name_write(const wchar_t *dir, const char *name)
{
    wchar_t path[1200];
    wchar_t temp[1200];
    FILE *file;

    name_path(dir, path, RICE_ARRAY_LEN(path));
    if (!name || !name[0])
        return DeleteFileW(path) || GetLastError() == ERROR_FILE_NOT_FOUND
                   ? RICE_SESSION_OK
                   : RICE_SESSION_ERR;
    if (!name_valid(name))
        return RICE_SESSION_ERR;
    _snwprintf(temp, RICE_ARRAY_LEN(temp), L"%s.%lu.tmp", path,
               (unsigned long)GetCurrentProcessId());
    file = _wfopen(temp, L"wb");
    if (!file)
        return RICE_SESSION_ERR;
    fwrite(name, 1, strlen(name), file);
    fflush(file);
    _commit(_fileno(file));
    if (fclose(file) != 0 || !MoveFileExW(temp, path, MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(temp);
        return RICE_SESSION_ERR;
    }
    return RICE_SESSION_OK;
}

/* ---------------------------------------------------------------- */
/* lifecycle                                                         */
/* ---------------------------------------------------------------- */

static void session_free(rice_session *session)
{
    if (!session)
        return;
    if (session->journal) {
        fclose(session->journal);
        session->journal = NULL;
    }
    lock_release(session->lock);
    session->lock = INVALID_HANDLE_VALUE;
    if (session->cs_ready)
        DeleteCriticalSection(&session->cs);
    free(session);
}

static rice_session *session_alloc(const char *id, const wchar_t *dir)
{
    rice_session *session = calloc(1, sizeof(*session));

    if (!session)
        return NULL;
    str_copy(session->id, sizeof(session->id), id);
    wcsncpy(session->dir, dir, RICE_ARRAY_LEN(session->dir) - 1);
    session->dir[RICE_ARRAY_LEN(session->dir) - 1] = 0;
    session->lock = INVALID_HANDLE_VALUE;
    InitializeCriticalSection(&session->cs);
    session->cs_ready = true;
    return session;
}

int rice_session_create(rice_session **out, const rice_session_options *options)
{
    rice_session_config config;
    rice_session *session;
    wchar_t root[1024];
    wchar_t dir[1200];
    wchar_t wide_id[64];
    char id[32];
    char meta[2048];
    int used;

    if (!out)
        return RICE_SESSION_ERR;
    *out = NULL;
    if (!session_root(root, RICE_ARRAY_LEN(root)))
        return RICE_SESSION_ERR;
    {
        int made = SHCreateDirectoryExW(NULL, root, NULL);

        if (made != ERROR_SUCCESS && made != ERROR_ALREADY_EXISTS)
            return RICE_SESSION_ERR;
    }

    make_id(id);
    if (!narrow_to_wide(id, wide_id, RICE_ARRAY_LEN(wide_id)))
        return RICE_SESSION_ERR;
    path_join(dir, RICE_ARRAY_LEN(dir), root, wide_id);
    {
        int made = SHCreateDirectoryExW(NULL, dir, NULL);

        if (made != ERROR_SUCCESS && made != ERROR_ALREADY_EXISTS)
            return RICE_SESSION_ERR;
    }

    session = session_alloc(id, dir);
    if (!session)
        return RICE_SESSION_ERR;
    session->write = true;

    session->lock = lock_acquire(dir);
    if (session->lock == INVALID_HANDLE_VALUE) {
        session_free(session);
        return RICE_SESSION_BUSY;
    }

    rice_session_config_load(&config);
    info_defaults(&session->info);
    str_copy(session->info.id, sizeof(session->info.id), id);
    session->info.type = options ? options->type : RICE_SESSION_INTERACTIVE;
    session->info.state = RICE_SESSION_RUNNING;
    session->info.foreground = true;
    session->info.run_active = true;
    session->info.journal_enabled = options ? options->journal : config.journal;
    session->info.created_ms = now_ms();
    session->info.updated_ms = session->info.created_ms;
    session->info.runs = 1;
    session->info.pid = GetCurrentProcessId();
    session->info.max_session = config.max_session;
    session->max_session = config.max_session;
    session->journal_enabled = session->info.journal_enabled;
    if (options && options->shell)
        str_copy(session->info.shell, sizeof(session->info.shell), options->shell);
    {
        wchar_t cwd[1024];

        if (GetCurrentDirectoryW(RICE_ARRAY_LEN(cwd), cwd))
            wide_to_narrow(cwd, session->info.cwd, sizeof(session->info.cwd));
    }
    wide_to_narrow(dir, session->info.path, sizeof(session->info.path));

    {
        wchar_t path[1200];

        path_join(path, RICE_ARRAY_LEN(path), dir, L"journal");
        session->journal = _wfopen(path, L"w+b");
    }
    if (!session->journal || !journal_write_header(session->journal)) {
        session_free(session);
        return RICE_SESSION_ERR;
    }
    session->journal_offset = JOURNAL_HEADER;
    session->seq = 0;

    used = snprintf(meta, sizeof(meta),
                    "type=%s\nshell=%s\ncwd=%s\njournal=%d\n",
                    session->info.type == RICE_SESSION_DISPOSABLE
                        ? "disposable"
                        : "interactive",
                    session->info.shell, session->info.cwd,
                    session->info.journal_enabled ? 1 : 0);
    if (used > 0)
        journal_append(session, RICE_EVENT_META, meta, (size_t)used);
    if (options && options->command && options->command[0])
        journal_append(session, RICE_EVENT_RUN_START, options->command,
                       strlen(options->command));

    rice_session_snapshot(session);
    if (options && options->name)
        name_write(dir, options->name);

    if (config.max_total || config.retention_ms)
        rice_session_prune(false, false, 0, NULL, NULL);

    *out = session;
    return RICE_SESSION_OK;
}

typedef struct {
    bool run_active;
    bool last_was_exit;
} run_track;

static void track_record(void *user, rice_event_type type, const void *data,
                         size_t len, unsigned long long ts)
{
    run_track *track = user;

    (void)data;
    (void)len;
    (void)ts;
    if (type == RICE_EVENT_RUN_START) {
        track->run_active = true;
        track->last_was_exit = false;
    } else if (type == RICE_EVENT_RUN_EXIT) {
        track->run_active = false;
        track->last_was_exit = true;
    }
}

int rice_session_open(rice_session **out, const char *id, bool write)
{
    rice_session *session;
    wchar_t dir[1200];
    char full_id[32];
    int rc;

    if (!out)
        return RICE_SESSION_ERR;
    *out = NULL;
    rc = rice_session_find(id, full_id, sizeof(full_id));
    if (rc != RICE_SESSION_OK)
        return rc;
    if (!session_dir(full_id, dir, RICE_ARRAY_LEN(dir)) || !dir_exists(dir))
        return RICE_SESSION_NOT_FOUND;

    session = session_alloc(full_id, dir);
    if (!session)
        return RICE_SESSION_ERR;
    session->write = write;

    if (write) {
        session->lock = lock_acquire(dir);
        if (session->lock == INVALID_HANDLE_VALUE) {
            session_free(session);
            return RICE_SESSION_BUSY;
        }
    }

    {
        wchar_t path[1200];

        path_join(path, RICE_ARRAY_LEN(path), dir, L"journal");
        session->journal = _wfopen(path, write ? L"r+b" : L"rb");
        if (!session->journal && write) {
            session->journal = _wfopen(path, L"w+b");
            if (session->journal)
                journal_write_header(session->journal);
        }
    }
    if (!session->journal) {
        session_free(session);
        return RICE_SESSION_NOT_FOUND;
    }

    info_defaults(&session->info);
    str_copy(session->info.id, sizeof(session->info.id), full_id);
    wide_to_narrow(dir, session->info.path, sizeof(session->info.path));
    if (!meta_load(dir, &session->info))
        session->info.state = RICE_SESSION_EXITED;
    name_read(dir, session->info.name, sizeof(session->info.name));

    if (write && !journal_read_header(session->journal)) {
        /* Torn or missing header: only safe to reset when nothing else
         * could be valid. */
        journal_truncate(session->journal, 0);
        journal_write_header(session->journal);
    }
    if (!write && !journal_read_header(session->journal)) {
        session_free(session);
        return RICE_SESSION_NOT_FOUND;
    }

    {
        wchar_t path[1200];
        unsigned long long size;
        unsigned long long start;
        scan_result scan;
        run_track track;

        path_join(path, RICE_ARRAY_LEN(path), dir, L"journal");
        size = file_size(path);
        start = session->info.journal_offset;
        if (start < JOURNAL_HEADER || start > size)
            start = JOURNAL_HEADER;
        track.run_active = session->info.run_active;
        track.last_was_exit = false;
        journal_scan(session->journal, start,
                     write ? track_record : NULL, &track, &scan);
        if (scan.damaged) {
            session->damaged = true;
            if (write) {
                session_free(session);
                return RICE_SESSION_ERR;
            }
        }
        if (write && scan.torn)
            journal_truncate(session->journal, scan.good);
        session->journal_offset = write ? scan.good : size;
        session->seq = session->info.seq;
        if (scan.saw_record && scan.max_seq + 1 > session->seq)
            session->seq = scan.max_seq + 1;
        if (session->seq == 0)
            session->seq = 1;
        session->info.journal_bytes = file_size(path);
        session->max_session = session->info.max_session;
        session->journal_enabled = session->info.journal_enabled;

        if (write) {
            bool recovered = false;

            if (track.run_active || (!track.last_was_exit &&
                                     session->info.state == RICE_SESSION_RUNNING)) {
                static const char payload[] = "code=-1 reason=orphaned";

                journal_append(session, RICE_EVENT_RUN_EXIT, payload,
                               sizeof(payload) - 1);
                session->info.run_active = false;
                session->info.exit_code = -1;
                str_copy(session->info.exit_reason,
                         sizeof(session->info.exit_reason), "orphaned");
                if (session->info.type == RICE_SESSION_DISPOSABLE)
                    session->info.state = RICE_SESSION_CLOSED;
                else
                    session->info.state = RICE_SESSION_EXITED;
                recovered = true;
            } else if (session->info.state == RICE_SESSION_RUNNING) {
                session->info.state = RICE_SESSION_EXITED;
                recovered = true;
            }
            if (recovered) {
                session->info.updated_ms = now_ms();
                rice_session_snapshot(session);
            }
        }
    }

    if (write)
        _fseeki64(session->journal, (long long)session->journal_offset, SEEK_SET);
    *out = session;
    return RICE_SESSION_OK;
}

int rice_session_event(rice_session *session, rice_event_type type,
                       const void *data, size_t len)
{
    int rc = RICE_SESSION_OK;

    if (!session || !session->write)
        return RICE_SESSION_ERR;
    EnterCriticalSection(&session->cs);

    if (!session->journal_enabled &&
        (type == RICE_EVENT_INPUT || type == RICE_EVENT_OUTPUT)) {
        LeaveCriticalSection(&session->cs);
        return RICE_SESSION_OK;
    }
    if (session->truncated && type == RICE_EVENT_OUTPUT) {
        LeaveCriticalSection(&session->cs);
        return RICE_SESSION_OK;
    }
    if (session->max_session && type == RICE_EVENT_OUTPUT &&
        session->journal_offset + RECORD_HEADER + len > session->max_session) {
        static const char note[] = "journal size limit reached";

        session->truncated = true;
        journal_append(session, RICE_EVENT_TRUNCATED, note, sizeof(note) - 1);
        rc = RICE_SESSION_OK;
    } else {
        rc = journal_append(session, type, data, len);
    }

    LeaveCriticalSection(&session->cs);
    return rc;
}

int rice_session_snapshot(rice_session *session)
{
    int rc;

    if (!session || !session->write)
        return RICE_SESSION_ERR;
    EnterCriticalSection(&session->cs);
    session->info.journal_offset = session->journal_offset;
    session->info.seq = session->seq;
    session->info.journal_bytes = session->journal_offset;
    session->info.updated_ms = now_ms();
    if (session->journal)
        fflush(session->journal);
    rc = meta_save(session->dir, &session->info) ? RICE_SESSION_OK
                                                : RICE_SESSION_ERR;
    LeaveCriticalSection(&session->cs);
    return rc;
}

int rice_session_set_name(rice_session *session, const char *name)
{
    if (!session)
        return RICE_SESSION_ERR;
    return name_write(session->dir, name);
}

const char *rice_session_id(const rice_session *session)
{
    return session ? session->id : "";
}

void rice_session_close(rice_session *session, int exit_code,
                        const char *reason)
{
    if (!session)
        return;
    if (session->write) {
        if (session->info.run_active) {
            char payload[128];
            int used = snprintf(payload, sizeof(payload), "code=%d reason=%s",
                                exit_code, reason ? reason : "normal");

            EnterCriticalSection(&session->cs);
            if (used > 0)
                journal_append(session, RICE_EVENT_RUN_EXIT, payload,
                               (size_t)used);
            session->info.run_active = false;
            session->info.exit_code = exit_code;
            str_copy(session->info.exit_reason,
                     sizeof(session->info.exit_reason),
                     reason ? reason : "normal");
            session->info.state =
                session->info.type == RICE_SESSION_DISPOSABLE
                    ? RICE_SESSION_CLOSED
                    : RICE_SESSION_EXITED;
            LeaveCriticalSection(&session->cs);
            rice_session_snapshot(session);
        }
        if (session->journal) {
            fflush(session->journal);
            _commit(_fileno(session->journal));
        }
    }
    session_free(session);
}

int rice_session_info_get(rice_session *session, rice_session_info *info)
{
    if (!session || !info)
        return RICE_SESSION_ERR;
    *info = session->info;
    info->damaged = session->damaged;
    return RICE_SESSION_OK;
}

int rice_session_replay(rice_session *session, rice_session_record_fn fn,
                        void *user)
{
    scan_result scan;

    if (!session)
        return RICE_SESSION_ERR;
    if (!journal_read_header(session->journal))
        return RICE_SESSION_ERR;
    journal_scan(session->journal, JOURNAL_HEADER, fn, user, &scan);
    return scan.damaged ? RICE_SESSION_ERR : RICE_SESSION_OK;
}

/* ---------------------------------------------------------------- */
/* discovery                                                         */
/* ---------------------------------------------------------------- */

static int fill_info(const wchar_t *dir, const wchar_t *filename,
                     rice_session_info *info)
{
    wchar_t journal[1200];

    info_defaults(info);
    if (!wide_to_narrow(filename, info->id, sizeof(info->id)))
        return RICE_SESSION_ERR;
    wide_to_narrow(dir, info->path, sizeof(info->path));
    if (!meta_load(dir, info)) {
        info->state = RICE_SESSION_EXITED;
        info->run_active = false;
    }
    name_read(dir, info->name, sizeof(info->name));
    path_join(journal, RICE_ARRAY_LEN(journal), dir, L"journal");
    info->journal_bytes = file_size(journal);
    return RICE_SESSION_OK;
}

int rice_session_enumerate(rice_session_info_fn fn, void *user)
{
    wchar_t root[1024];
    wchar_t pattern[1200];
    WIN32_FIND_DATAW data;
    HANDLE find;

    if (!session_root(root, RICE_ARRAY_LEN(root)))
        return RICE_SESSION_OK;
    path_join(pattern, RICE_ARRAY_LEN(pattern), root, L"*");
    find = FindFirstFileW(pattern, &data);
    if (find == INVALID_HANDLE_VALUE)
        return RICE_SESSION_OK;
    do {
        rice_session_info info;
        wchar_t dir[1200];

        if (!(data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
            continue;
        if (wcscmp(data.cFileName, L".") == 0 ||
            wcscmp(data.cFileName, L"..") == 0 ||
            wcscmp(data.cFileName, L".trash") == 0)
            continue;
        path_join(dir, RICE_ARRAY_LEN(dir), root, data.cFileName);
        if (fill_info(dir, data.cFileName, &info) != RICE_SESSION_OK)
            continue;
        if (fn && fn(user, &info) != 0)
            break;
    } while (FindNextFileW(find, &data));
    FindClose(find);
    return RICE_SESSION_OK;
}

typedef struct {
    const char *hint;
    char match[32];
    int matches;
} find_state;

static int find_visit(void *user, const rice_session_info *info)
{
    find_state *state = user;
    bool hit;

    if (state->hint[0] == '@')
        hit = strcmp(info->name, state->hint + 1) == 0;
    else
        hit = strncmp(info->id, state->hint, strlen(state->hint)) == 0;
    if (hit) {
        if (state->matches == 0)
            str_copy(state->match, sizeof(state->match), info->id);
        state->matches++;
    }
    return 0;
}

int rice_session_find(const char *hint, char *id_out, size_t cap)
{
    find_state state;

    if (!hint || !hint[0] || !id_out || cap == 0)
        return RICE_SESSION_NOT_FOUND;
    if (hint[0] != '@' && strlen(hint) > 26)
        return RICE_SESSION_NOT_FOUND;
    memset(&state, 0, sizeof(state));
    state.hint = hint;
    rice_session_enumerate(find_visit, &state);
    if (state.matches == 0)
        return RICE_SESSION_NOT_FOUND;
    if (state.matches > 1)
        return RICE_SESSION_AMBIGUOUS;
    str_copy(id_out, cap, state.match);
    return RICE_SESSION_OK;
}

int rice_session_rename(const char *hint, const char *name)
{
    char id[32];
    wchar_t dir[1200];
    int rc = rice_session_find(hint, id, sizeof(id));

    if (rc != RICE_SESSION_OK)
        return rc;
    if (!session_dir(id, dir, RICE_ARRAY_LEN(dir)) || !dir_exists(dir))
        return RICE_SESSION_NOT_FOUND;
    return name_write(dir, name);
}

int rice_session_delete(const char *hint)
{
    char id[32];
    wchar_t dir[1200];
    wchar_t trash[1200];
    wchar_t trash_root[1200];
    HANDLE lock;
    int rc = rice_session_find(hint, id, sizeof(id));

    if (rc != RICE_SESSION_OK)
        return rc;
    if (!session_dir(id, dir, RICE_ARRAY_LEN(dir)) || !dir_exists(dir))
        return RICE_SESSION_NOT_FOUND;
    lock = lock_acquire(dir);
    if (lock == INVALID_HANDLE_VALUE)
        return RICE_SESSION_BUSY;
    lock_release(lock);

    {
        wchar_t root[1024];

        session_root(root, RICE_ARRAY_LEN(root));
        path_join(trash_root, RICE_ARRAY_LEN(trash_root), root, L".trash");
        SHCreateDirectoryExW(NULL, trash_root, NULL);
        _snwprintf(trash, RICE_ARRAY_LEN(trash), L"%s\\%s.%lu", trash_root, id,
                   (unsigned long)GetCurrentProcessId());
    }
    if (!MoveFileExW(dir, trash, MOVEFILE_REPLACE_EXISTING))
        return RICE_SESSION_ERR;
    remove_tree(trash);
    return RICE_SESSION_OK;
}

/* ---------------------------------------------------------------- */
/* config and pruning                                                */
/* ---------------------------------------------------------------- */

static unsigned long long parse_size(const char *text)
{
    char *end = NULL;
    unsigned long long value = _strtoui64(text, &end, 10);
    char suffix = 0;

    while (end && (*end == ' ' || *end == '\t'))
        end++;
    if (end && *end)
        suffix = *end;
    if (suffix == 'k' || suffix == 'K')
        value *= 1024ULL;
    else if (suffix == 'm' || suffix == 'M')
        value *= 1024ULL * 1024ULL;
    else if (suffix == 'g' || suffix == 'G')
        value *= 1024ULL * 1024ULL * 1024ULL;
    return value;
}

static unsigned long long parse_duration(const char *text)
{
    char *end = NULL;
    unsigned long long value = _strtoui64(text, &end, 10);
    char suffix = 0;

    if (strcmp(text, "forever") == 0 || value == 0)
        return 0;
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

void rice_session_config_load(rice_session_config *config)
{
    wchar_t dir[1024];
    wchar_t path[1200];
    FILE *file;
    char line[1024];
    bool in_session = true;

    memset(config, 0, sizeof(*config));
    config->journal = true;
    if (!config_dir(dir, RICE_ARRAY_LEN(dir)))
        return;
    path_join(path, RICE_ARRAY_LEN(path), dir, L"config.ini");
    file = _wfopen(path, L"rb");
    if (!file)
        return;
    while (fgets(line, sizeof(line), file)) {
        char *eq;
        char *key = line;
        char *value;
        size_t len = strlen(line);

        while (len && (line[len - 1] == '\n' || line[len - 1] == '\r'))
            line[--len] = 0;
        while (*key == ' ' || *key == '\t')
            key++;
        if (*key == '#' || *key == ';' || !*key)
            continue;
        if (*key == '[') {
            in_session = strncmp(key, "[session]", 9) == 0;
            continue;
        }
        if (!in_session)
            continue;
        eq = strchr(key, '=');
        if (!eq)
            continue;
        *eq = 0;
        value = eq + 1;
        while (*value == ' ' || *value == '\t')
            value++;
        if (strcmp(key, "journal") == 0)
            config->journal = !(strcmp(value, "off") == 0 ||
                                strcmp(value, "false") == 0 ||
                                strcmp(value, "0") == 0);
        else if (strcmp(key, "retention") == 0)
            config->retention_ms = parse_duration(value);
        else if (strcmp(key, "max_total") == 0)
            config->max_total = parse_size(value);
        else if (strcmp(key, "max_session") == 0)
            config->max_session = parse_size(value);
    }
    fclose(file);
}

typedef struct {
    rice_session_info *items;
    size_t count;
    size_t cap;
    unsigned long long total;
} prune_list;

static int prune_collect(void *user, const rice_session_info *info)
{
    prune_list *list = user;

    if (list->count == list->cap) {
        size_t cap = list->cap ? list->cap * 2 : 64;
        rice_session_info *items = realloc(list->items, cap * sizeof(*items));

        if (!items)
            return 1;
        list->items = items;
        list->cap = cap;
    }
    list->items[list->count++] = *info;
    list->total += info->journal_bytes;
    return 0;
}

static int compare_updated(const void *a, const void *b)
{
    const rice_session_info *left = a;
    const rice_session_info *right = b;

    if (left->updated_ms < right->updated_ms)
        return -1;
    if (left->updated_ms > right->updated_ms)
        return 1;
    return 0;
}

int rice_session_prune(bool dry_run, bool all, unsigned long long older_ms,
                       rice_session_info_fn report, void *user)
{
    rice_session_config config;
    prune_list list;
    unsigned long long now = now_ms();
    unsigned long long retention;
    size_t i;

    memset(&list, 0, sizeof(list));
    rice_session_config_load(&config);
    retention = older_ms ? older_ms : config.retention_ms;
    rice_session_enumerate(prune_collect, &list);
    if (list.count > 1)
        qsort(list.items, list.count, sizeof(*list.items), compare_updated);

    for (i = 0; i < list.count; i++) {
        rice_session_info *info = &list.items[i];
        bool eligible = all || info->state == RICE_SESSION_EXITED ||
                        info->state == RICE_SESSION_CLOSED;
        bool expired = all ||
                       (retention && now > info->updated_ms + retention);

        if (!eligible || !expired || !info->path[0])
            continue;
        if (report && report(user, info) != 0)
            break;
        if (!dry_run && rice_session_delete(info->id) == RICE_SESSION_OK)
            list.total -= info->journal_bytes;
        info->path[0] = 0;
    }

    if (config.max_total) {
        for (i = 0; i < list.count && list.total > config.max_total; i++) {
            rice_session_info *info = &list.items[i];

            if (!info->path[0])
                continue;
            if (info->state != RICE_SESSION_EXITED &&
                info->state != RICE_SESSION_CLOSED)
                continue;
            if (report && report(user, info) != 0)
                break;
            if (!dry_run && rice_session_delete(info->id) == RICE_SESSION_OK)
                list.total -= info->journal_bytes;
            info->path[0] = 0;
        }
    }

    free(list.items);
    return RICE_SESSION_OK;
}

/* ---------------------------------------------------------------- */
/* preview                                                           */
/* ---------------------------------------------------------------- */

typedef struct {
    bool raw;
    bool text;
    int escape; /* 0 none, 1 after ESC, 2 CSI, 3 OSC, 4 OSC after ESC */
} preview_state;

static void preview_text(preview_state *state, const unsigned char *data,
                         size_t len)
{
    size_t i;

    for (i = 0; i < len; i++) {
        unsigned char byte = data[i];

        switch (state->escape) {
        case 1:
            if (byte == '[')
                state->escape = 2;
            else if (byte == ']')
                state->escape = 3;
            else
                state->escape = 0;
            continue;
        case 2:
            if (byte >= 0x40 && byte <= 0x7E)
                state->escape = 0;
            continue;
        case 3:
            if (byte == 0x07)
                state->escape = 0;
            else if (byte == 0x1B)
                state->escape = 4;
            continue;
        case 4:
            state->escape = byte == '\\' ? 0 : 3;
            continue;
        default:
            break;
        }
        if (byte == 0x1B) {
            state->escape = 1;
        } else if (byte == '\n' || byte == '\t') {
            fputc(byte, stdout);
        } else if (byte == '\r') {
            /* drop: the journal keeps CRLF and TUI redraws */
        } else if (byte >= 0x20 && byte != 0x7F) {
            fputc(byte, stdout);
        }
    }
}

static void preview_record(void *user, rice_event_type type, const void *data,
                           size_t len, unsigned long long ts)
{
    preview_state *state = user;

    (void)ts;
    if (type != RICE_EVENT_OUTPUT && !(state->raw && type == RICE_EVENT_INPUT))
        return;
    if (state->text)
        preview_text(state, data, len);
    else {
        fwrite(data, 1, len, stdout);
        fflush(stdout);
    }
}

int rice_session_preview(const char *hint, bool raw, bool text, bool follow)
{
    rice_session *session = NULL;
    preview_state state;
    unsigned long long pos = JOURNAL_HEADER;
    int rc;

    memset(&state, 0, sizeof(state));
    state.raw = raw;
    state.text = text;
    rc = rice_session_open(&session, hint, false);
    if (rc != RICE_SESSION_OK)
        return rc;
    for (;;) {
        scan_result scan;
        wchar_t journal[1200];
        unsigned long long size;

        journal_scan(session->journal, pos, preview_record, &state, &scan);
        pos = scan.good;
        if (!follow)
            break;
        path_join(journal, RICE_ARRAY_LEN(journal), session->dir, L"journal");
        size = file_size(journal);
        if (size < pos)
            break;
        clearerr(session->journal);
        Sleep(100);
    }
    fflush(stdout);
    rice_session_close(session, 0, NULL);
    return RICE_SESSION_OK;
}
