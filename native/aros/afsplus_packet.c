/* SPDX-License-Identifier: BSD-2-Clause */

#include "afsplus_packet.h"

#ifndef AFSPLUS_AROS_TRACE_STARTUP
#define AFSPLUS_AROS_TRACE_STARTUP 0
#endif

#if AFSPLUS_AROS_TRACE_STARTUP
extern void afsplus_aros_trace_stage(const char *stage);
#define AFSPLUS_PACKET_TRACE(stage) afsplus_aros_trace_stage(stage)
#else
#define AFSPLUS_PACKET_TRACE(stage) ((void)0)
#endif

#include <dos/dos.h>
#include <dos/dosextens.h>
#include <dos/dosasl.h>
#include <dos/exall.h>
#include <dos/record.h>
#include <aros/stdc/string.h>

#define AFSPLUS_NATIVE_LOCK_MAGIC UINT32_C(0x41464c4b)
#define AFSPLUS_NATIVE_FILE_MAGIC UINT32_C(0x41464648)
#define AFSPLUS_UNIX_TO_AMIGA_EPOCH INT64_C(252460800)
#define AFSPLUS_SECONDS_PER_DAY INT64_C(86400)
#define AFSPLUS_SECONDS_PER_MINUTE INT64_C(60)
#define AFSPLUS_TICKS_PER_SECOND UINT32_C(50)
/* fib_Comment holds a length byte and 79 characters; ACTION_SET_COMMENT
 * refuses more and every report is cut to it. */
#define AFSPLUS_DOS_COMMENT_MAX 79
/* Return control to DOS even when the caller supplied a huge buffer. */
#define AFSPLUS_EXALL_BATCH 32

/* One directory entry read from the filesystem that did not fit the caller's
 * ExAll buffer. It is returned first by the next ACTION_EXAMINE_ALL. */
struct AfsplusArosPendingEntry {
    struct AfsplusArosFileInfo info;
    uint8_t name[AFSPLUS_EXT_NAME_MAX];
    uint8_t comment[AFSPLUS_DOS_COMMENT_MAX];
    uint32_t comment_length;
};

struct AfsplusArosNativeLock {
    struct FileLock public_lock;
    uint32_t magic;
    struct AfsplusArosPacketContext *owner;
    uint64_t id;
    struct AfsplusArosNativeLock *next;
    /* Allocated by the first ACTION_EXAMINE_ALL on this lock. */
    struct AfsplusArosPendingEntry *exall;
    uint32_t exall_pending;
    /* eac_LastKey of the one ExAll sequence that owns the directory cursor,
     * zero when none does. */
    uint32_t exall_key;
};

struct AfsplusArosNativeFile {
    uint32_t magic;
    uint32_t writable;
    struct AfsplusArosPacketContext *owner;
    uint64_t id;
    struct AfsplusArosNativeFile *next;
};

/* A NotifyRequest's watch, or with request NULL a watch of the extension
 * transport, which records that it fired until WATCH_TAKE reads it. */
struct AfsplusArosNativeNotify {
    struct NotifyRequest *request;
    uint64_t watch;
    uint32_t fired;
    /* WAIT_REPLY owns one reusable allocation, lent out until ReplyMsg. */
    struct NotifyMessage *reserved;
    uint32_t in_flight;
    struct AfsplusArosNativeNotify *next;
};

/* Bound on waiting ACTION_LOCK_RECORD packets; one more answers
 * ERROR_LOCK_TIMEOUT at once. */
#define AFSPLUS_AROS_PARKED_MAX 16

struct AfsplusArosParked {
    struct DosPacket *packet;
    struct AfsplusArosNativeFile *file;
    uint64_t offset;
    uint64_t length;
    uint32_t exclusive;
    uint32_t remaining_ticks;
    uint32_t packet64;
};

/* Distinct packet types and error codes counted by name; further ones are
 * summed in one extra slot. A handler sees a few dozen of each. */
#define AFSPLUS_AROS_COUNT_KEYS 64

struct AfsplusArosCountTable {
    struct AfsplusExtPacketCount slots[AFSPLUS_AROS_COUNT_KEYS + 1];
    uint32_t used;
    uint32_t overflowed;
};

struct AfsplusArosPacketContext {
    struct AfsplusAros *filesystem;
    struct MsgPort *handler_port;
    BPTR volume_node;
    void *callback_context;
    AfsplusArosPacketAllocate allocate;
    AfsplusArosPacketFree free;
    AfsplusArosPacketNow now;
    int32_t (*minutes_west)(void *context);
    struct AfsplusArosNativeLock *locks;
    struct AfsplusArosNativeFile *files;
    struct AfsplusArosNativeNotify *notifies;
    AfsplusArosPacketNotify notify;
    AfsplusArosPacketRelabel relabel;
    AfsplusArosPacketComplete complete;
    AfsplusArosPacketTraceTake trace_take;
    AfsplusArosPacketFormat format;
    AfsplusArosPacketAuthorizeBackup authorize_backup;
    AfsplusArosPacketAuthorizeBackup authorize_restore;
    struct AfsplusArosCountTable by_action;
    struct AfsplusArosCountTable by_error;
    struct AfsplusArosParked parked[AFSPLUS_AROS_PARKED_MAX];
    uint32_t parked_count;
    uint32_t exall_serial;
    uint32_t inhibited;
    uint32_t quit;
    uint32_t media_removed;
    uint64_t groups;
    uint32_t revision;
    /* What AFSPLUS_EXT_COMMIT_POLICY answers. The handler pushes it: the
     * policy in force is the handler's, because it owns the clock that
     * delayed commit needs. */
    struct AfsplusExtCommitPolicy commit;
};

struct AfsplusPathOperation {
    const uint8_t *name;
    uint32_t length;
    uint32_t parent;
};

struct AfsplusResolvedParent {
    uint64_t id;
    uint32_t owned;
    const uint8_t *leaf;
    uint32_t leaf_length;
};

static int32_t packet_now(struct AfsplusArosPacketContext *context,
    int64_t *seconds, uint32_t *nanoseconds)
{
    int32_t error;

    if (context->now == NULL)
        return ERROR_ACTION_NOT_KNOWN;
    error = context->now(context->callback_context, seconds, nanoseconds);
    if (error == 0 && *nanoseconds >= UINT32_C(1000000000))
        return ERROR_BAD_NUMBER;
    return error;
}

static int32_t bstr_view(SIPTR raw, const uint8_t **bytes,
    uint32_t *length)
{
    size_t native_length;
    BSTR value;

    if (raw == 0 || bytes == NULL || length == NULL)
        return ERROR_INVALID_COMPONENT_NAME;
    value = (BSTR)raw;
#ifdef AROS_FAST_BSTR
    native_length = strlen((const char *)AROS_BSTR_ADDR(value));
#else
    native_length = (size_t)AROS_BSTR_strlen(value);
#endif
    if (native_length > UINT32_MAX)
        return ERROR_LINE_TOO_LONG;
    *bytes = (const uint8_t *)AROS_BSTR_ADDR(value);
    *length = (uint32_t)native_length;
    return 0;
}

static struct AfsplusArosNativeLock *find_lock(
    struct AfsplusArosPacketContext *context, BPTR raw)
{
    struct AfsplusArosNativeLock *lock;
    void *candidate;

    if (raw == BNULL)
        return NULL;
    candidate = BADDR(raw);
    for (lock = context->locks; lock != NULL; lock = lock->next)
        if ((void *)lock == candidate && lock->magic == AFSPLUS_NATIVE_LOCK_MAGIC
            && lock->owner == context)
            return lock;
    return NULL;
}

static struct AfsplusArosNativeFile *find_file(
    struct AfsplusArosPacketContext *context, BPTR raw)
{
    struct AfsplusArosNativeFile *file;
    void *candidate;

    if (raw == BNULL)
        return NULL;
    candidate = BADDR(raw);
    for (file = context->files; file != NULL; file = file->next)
        if ((void *)file == candidate && file->magic == AFSPLUS_NATIVE_FILE_MAGIC
            && file->owner == context)
            return file;
    return NULL;
}

static int32_t lock_id(struct AfsplusArosPacketContext *context, BPTR raw,
    uint64_t *id)
{
    struct AfsplusArosNativeLock *lock;

    if (raw == BNULL)
    {
        *id = 0;
        return 0;
    }
    lock = find_lock(context, raw);
    if (lock == NULL)
        return ERROR_INVALID_LOCK;
    *id = lock->id;
    return 0;
}

static uint32_t ffi_access(LONG access, int32_t *error)
{
    if (access == SHARED_LOCK)
        return AFSPLUS_AROS_LOCK_SHARED;
    if (access == EXCLUSIVE_LOCK)
        return AFSPLUS_AROS_LOCK_EXCLUSIVE;
    *error = ERROR_BAD_NUMBER;
    return AFSPLUS_AROS_LOCK_SHARED;
}

static uint32_t ffi_seek_mode(LONG mode, int32_t *error)
{
    if (mode == OFFSET_BEGINNING)
        return AFSPLUS_AROS_SEEK_BEGINNING;
    if (mode == OFFSET_CURRENT)
        return AFSPLUS_AROS_SEEK_CURRENT;
    if (mode == OFFSET_END)
        return AFSPLUS_AROS_SEEK_END;
    *error = ERROR_SEEK_ERROR;
    return AFSPLUS_AROS_SEEK_BEGINNING;
}

static struct AfsplusArosNativeLock *reserve_lock(
    struct AfsplusArosPacketContext *context, LONG access, int32_t *error)
{
    struct AfsplusArosNativeLock *lock;

    lock = context->allocate(context->callback_context, sizeof(*lock));
    if (lock == NULL)
    {
        *error = ERROR_NO_FREE_STORE;
        return NULL;
    }
    memset(lock, 0, sizeof(*lock));
    lock->public_lock.fl_Key = (IPTR)lock;
    lock->public_lock.fl_Access = access;
    lock->public_lock.fl_Task = context->handler_port;
    lock->public_lock.fl_Volume = context->volume_node;
    lock->magic = AFSPLUS_NATIVE_LOCK_MAGIC;
    lock->owner = context;
    return lock;
}

static void publish_lock(struct AfsplusArosPacketContext *context,
    struct AfsplusArosNativeLock *lock, uint64_t id)
{
    lock->id = id;
    lock->next = context->locks;
    context->locks = lock;
}

static void discard_reserved_lock(struct AfsplusArosPacketContext *context,
    struct AfsplusArosNativeLock *lock)
{
    lock->magic = 0;
    context->free(context->callback_context, lock, sizeof(*lock));
}

static struct AfsplusArosNativeLock *wrap_lock(
    struct AfsplusArosPacketContext *context, uint64_t id, LONG access,
    int32_t *error)
{
    struct AfsplusArosNativeLock *lock;

    if (id == 0)
    {
        *error = ERROR_INVALID_LOCK;
        return NULL;
    }
    lock = reserve_lock(context, access, error);
    if (lock != NULL)
        publish_lock(context, lock, id);
    return lock;
}

static struct AfsplusArosNativeFile *reserve_file(
    struct AfsplusArosPacketContext *context, uint32_t writable,
    int32_t *error)
{
    struct AfsplusArosNativeFile *file;

    file = context->allocate(context->callback_context, sizeof(*file));
    if (file == NULL)
    {
        *error = ERROR_NO_FREE_STORE;
        return NULL;
    }
    memset(file, 0, sizeof(*file));
    file->magic = AFSPLUS_NATIVE_FILE_MAGIC;
    file->writable = writable;
    file->owner = context;
    return file;
}

static void publish_file(struct AfsplusArosPacketContext *context,
    struct AfsplusArosNativeFile *file, uint64_t id)
{
    file->id = id;
    file->next = context->files;
    context->files = file;
}

static void discard_reserved_file(struct AfsplusArosPacketContext *context,
    struct AfsplusArosNativeFile *file)
{
    file->magic = 0;
    context->free(context->callback_context, file, sizeof(*file));
}

static void unlink_lock(struct AfsplusArosPacketContext *context,
    struct AfsplusArosNativeLock *lock)
{
    struct AfsplusArosNativeLock **link;

    for (link = &context->locks; *link != NULL; link = &(*link)->next)
        if (*link == lock)
        {
            *link = lock->next;
            lock->magic = 0;
            if (lock->exall != NULL)
                context->free(context->callback_context, lock->exall,
                    sizeof(*lock->exall));
            context->free(context->callback_context, lock, sizeof(*lock));
            return;
        }
}

static void unlink_file(struct AfsplusArosPacketContext *context,
    struct AfsplusArosNativeFile *file)
{
    struct AfsplusArosNativeFile **link;

    for (link = &context->files; *link != NULL; link = &(*link)->next)
        if (*link == file)
        {
            *link = file->next;
            file->magic = 0;
            context->free(context->callback_context, file, sizeof(*file));
            return;
        }
}

static void release_temporary_lock(struct AfsplusArosPacketContext *context,
    uint64_t id, uint32_t owned)
{
    if (owned && id != 0)
        (void)afsplus_aros_free_lock(context->filesystem, id);
}

static uint32_t path_start(const uint8_t *path, uint32_t length)
{
    uint32_t i;
    uint32_t start = 0;

    for (i = 0; i < length; i++)
        if (path[i] == ':')
            start = i + 1;
    return start;
}

static uint32_t next_path_operation(const uint8_t *path, uint32_t length,
    uint32_t *at, struct AfsplusPathOperation *operation)
{
    uint32_t start;

    if (*at >= length)
        return 0;
    start = *at;
    while (*at < length && path[*at] != '/')
        (*at)++;
    operation->name = path + start;
    operation->length = *at - start;
    operation->parent = operation->length == 0;
    if (*at < length)
        (*at)++;
    return 1;
}

static int32_t resolve_path_lock(struct AfsplusArosPacketContext *context,
    uint64_t base, const uint8_t *path, uint32_t length, uint32_t access,
    uint64_t *output)
{
    struct AfsplusPathOperation operation;
    struct AfsplusPathOperation ignored;
    uint32_t at = path_start(path, length);
    uint32_t owned = 0;
    uint64_t current = base;
    int32_t error;

    /* A library that resolves the whole path does it in one call and makes
     * one lock; the loop below stays for a library that does not offer the
     * group. */
    if ((context->groups & AFSPLUS_AROS_GROUP_PATHS) != 0)
        return afsplus_aros_locate_path(context->filesystem, base, path,
            length, access, output);

    if (at != 0)
        current = 0;

    if (!next_path_operation(path, length, &at, &operation))
        return afsplus_aros_locate(context->filesystem, current, NULL, 0,
            access, output);

    do
    {
        uint32_t peek = at;
        uint32_t final = !next_path_operation(path, length, &peek, &ignored);
        uint32_t step_access = final ? access : AFSPLUS_AROS_LOCK_SHARED;
        uint64_t next = 0;

        if (operation.parent)
        {
            if (current != 0)
                error = afsplus_aros_parent_lock_with_access(
                    context->filesystem, current, step_access, &next);
            else
                error = 0;
            if (error == 0 && final && next == 0)
                error = afsplus_aros_locate(context->filesystem, 0, NULL, 0,
                    step_access, &next);
        }
        else
            error = afsplus_aros_locate(context->filesystem, current,
                operation.name, operation.length, step_access, &next);

        if (error != 0)
        {
            release_temporary_lock(context, current, owned);
            return error;
        }
        release_temporary_lock(context, current, owned);
        current = next;
        owned = current != 0;
    } while (next_path_operation(path, length, &at, &operation));

    *output = current;
    return 0;
}

static int32_t resolve_parent(struct AfsplusArosPacketContext *context,
    uint64_t base, const uint8_t *path, uint32_t length,
    struct AfsplusResolvedParent *result)
{
    uint32_t i;
    uint32_t colon = 0;
    uint32_t slash = UINT32_MAX;
    uint32_t leaf;
    uint32_t prefix_length;
    int32_t error;

    for (i = 0; i < length; i++)
    {
        if (path[i] == ':')
        {
            colon = i + 1;
            slash = UINT32_MAX;
        }
        else if (path[i] == '/' && i >= colon)
            slash = i;
    }
    leaf = slash != UINT32_MAX ? slash + 1 : colon;
    if (leaf >= length)
        return ERROR_INVALID_COMPONENT_NAME;

    result->leaf = path + leaf;
    result->leaf_length = length - leaf;
    result->id = base;
    result->owned = 0;

    if (slash == UINT32_MAX && colon == 0)
        return 0;
    /* Include the separator in the parent prefix. A trailing separator is
     * inert, while a second consecutive separator remains an empty component
     * and therefore performs the AmigaDOS parent operation. */
    prefix_length = slash != UINT32_MAX ? slash + 1 : colon;
    error = resolve_path_lock(context, base, path, prefix_length,
        AFSPLUS_AROS_LOCK_SHARED, &result->id);
    if (error == 0)
        result->owned = result->id != 0;
    return error;
}

static int32_t require_group(const struct AfsplusArosPacketContext *context,
    uint64_t group)
{
    return (context->groups & group) != 0 ? 0 : ERROR_ACTION_NOT_KNOWN;
}

static int64_t local_epoch(const struct AfsplusArosPacketContext *context)
{
    int32_t offset = context->minutes_west
        ? context->minutes_west(context->callback_context) : 0;
    return AFSPLUS_UNIX_TO_AMIGA_EPOCH + (int64_t)offset * 60;
}

static int32_t datestamp_to_unix(int64_t epoch, const struct DateStamp *date,
    int64_t *seconds, uint32_t *nanoseconds)
{
    if (date == NULL || date->ds_Days < 0 || date->ds_Minute < 0
        || date->ds_Minute >= 24 * 60 || date->ds_Tick < 0
        || date->ds_Tick >= 60 * (LONG)AFSPLUS_TICKS_PER_SECOND)
        return ERROR_BAD_NUMBER;
    *seconds = epoch
        + (int64_t)date->ds_Days * AFSPLUS_SECONDS_PER_DAY
        + (int64_t)date->ds_Minute * AFSPLUS_SECONDS_PER_MINUTE
        + date->ds_Tick / (LONG)AFSPLUS_TICKS_PER_SECOND;
    *nanoseconds = (uint32_t)(date->ds_Tick % (LONG)AFSPLUS_TICKS_PER_SECOND)
        * UINT32_C(20000000);
    return 0;
}

static uint32_t c_string_length(const uint8_t *text)
{
    uint32_t length = 0;

    while (text[length] != 0 && length < UINT32_MAX)
        length++;
    return length;
}

/* Resolves the object named by a DOS path to a base lock plus leaf. An empty
 * leaf ("", "VOL:" or "dir/") addresses the resolved lock's own object. */
static int32_t resolve_named_object(struct AfsplusArosPacketContext *context,
    uint64_t base, const uint8_t *path, uint32_t length,
    struct AfsplusResolvedParent *result)
{
    int32_t error = resolve_parent(context, base, path, length, result);

    if (error != ERROR_INVALID_COMPONENT_NAME)
        return error;
    result->leaf = path + length;
    result->leaf_length = 0;
    result->id = base;
    result->owned = 0;
    error = resolve_path_lock(context, base, path, length,
        AFSPLUS_AROS_LOCK_SHARED, &result->id);
    if (error == 0)
        result->owned = result->id != 0;
    return error;
}

/* ACTION_READ_LINK: finds the first soft link along path and writes the path
 * that dos.library retries with: the components before the link, the link
 * target, then the components after it. A target naming a volume replaces
 * the prefix. Returns the length, -2 when the buffer is too small, or -1 with
 * *error set. */
static SIPTR read_link_path(struct AfsplusArosPacketContext *context,
    uint64_t base, const uint8_t *path, uint32_t length, uint8_t *buffer,
    uint32_t capacity, int32_t *error)
{
    struct AfsplusPathOperation operation;
    uint32_t at = path_start(path, length);
    uint64_t current = at != 0 ? 0 : base;
    uint32_t owned = 0;

    *error = 0;
    for (;;)
    {
        uint32_t start = at;
        uint64_t next = 0;
        uint32_t required = 0;

        if (!next_path_operation(path, length, &at, &operation))
        {
            *error = ERROR_OBJECT_WRONG_TYPE;
            break;
        }
        if (operation.parent)
        {
            if (current != 0)
                *error = afsplus_aros_parent_lock_with_access(
                    context->filesystem, current, AFSPLUS_AROS_LOCK_SHARED,
                    &next);
        }
        else
        {
            *error = afsplus_aros_read_soft_link(context->filesystem,
                current, operation.name, operation.length, buffer, capacity,
                &required);
            if (*error == 0)
            {
                uint32_t rest = length - at;
                uint32_t prefix = start;
                uint32_t separator;
                uint32_t total;
                uint32_t i;

                release_temporary_lock(context, current, owned);
                if (required > capacity)
                    return -2;
                for (i = 0; i < required; i++)
                    if (buffer[i] == ':')
                        prefix = 0;
                separator = rest != 0 && required != 0
                    && buffer[required - 1] != '/'
                    && buffer[required - 1] != ':';
                if (required > UINT32_MAX - prefix
                    || rest > UINT32_MAX - prefix - required - separator - 1)
                    return -2;
                total = prefix + required + separator + rest;
                if (total + 1 > capacity)
                    return -2;
                memmove(buffer + prefix, buffer, required);
                memcpy(buffer, path, prefix);
                if (separator)
                    buffer[prefix + required] = '/';
                memcpy(buffer + prefix + required + separator, path + at,
                    rest);
                buffer[total] = 0;
                return (SIPTR)total;
            }
            if (*error != ERROR_OBJECT_WRONG_TYPE)
                break;
            *error = afsplus_aros_locate(context->filesystem, current,
                operation.name, operation.length, AFSPLUS_AROS_LOCK_SHARED,
                &next);
        }
        if (*error != 0)
            break;
        release_temporary_lock(context, current, owned);
        current = next;
        owned = current != 0;
    }
    release_temporary_lock(context, current, owned);
    return -1;
}

static void unix_to_datestamp(int64_t epoch, int64_t seconds, uint32_t nanoseconds,
    struct DateStamp *date)
{
    int64_t amiga;
    int64_t day_seconds;
    int64_t days;
    int64_t minutes;
    uint64_t ticks;

    if (seconds <= epoch)
        amiga = 0;
    else if (seconds >= epoch + ((int64_t)INT32_MAX + 1) * AFSPLUS_SECONDS_PER_DAY)
        amiga = ((int64_t)INT32_MAX + 1) * AFSPLUS_SECONDS_PER_DAY - 1;
    else
        amiga = seconds - epoch;
    days = amiga / AFSPLUS_SECONDS_PER_DAY;
    day_seconds = amiga % AFSPLUS_SECONDS_PER_DAY;
    minutes = day_seconds / AFSPLUS_SECONDS_PER_MINUTE;
    ticks = (uint64_t)(day_seconds % AFSPLUS_SECONDS_PER_MINUTE)
        * AFSPLUS_TICKS_PER_SECOND;
    ticks += nanoseconds / UINT32_C(20000000);

    date->ds_Days = (LONG)days;
    date->ds_Minute = (LONG)minutes;
    date->ds_Tick = ticks > INT32_MAX ? INT32_MAX : (LONG)ticks;
}

static const size_t exall_fixed_size[] =
{
    0,
    offsetof(struct ExAllData, ed_Type),
    offsetof(struct ExAllData, ed_Size),
    offsetof(struct ExAllData, ed_Prot),
    offsetof(struct ExAllData, ed_Days),
    offsetof(struct ExAllData, ed_Comment),
    offsetof(struct ExAllData, ed_OwnerUID),
    offsetof(struct ExAllData, ed_Size64),
    sizeof(struct ExAllData)
};

/* Appends one entry at *cursor when it fits before end. Strings follow the
 * fixed part and the next entry starts pointer-aligned. */
static uint32_t exall_append(int64_t epoch, uint8_t **cursor, uint8_t *end, LONG type,
    const struct AfsplusArosPendingEntry *source, struct ExAllData **last)
{
    struct ExAllData *entry = (struct ExAllData *)*cursor;
    size_t name_length = source->info.name_length;
    size_t need = exall_fixed_size[type] + name_length + 1
        + (type >= ED_COMMENT ? (size_t)source->comment_length + 1 : 0);
    uint8_t *strings;

    /* The entry's own bytes decide whether it fits; the padding only places
     * the next entry and may run past a buffer this entry exactly fills. */
    if (need > (size_t)(end - *cursor))
        return 0;
    need = (need + sizeof(void *) - 1) & ~(sizeof(void *) - 1);
    if (need > (size_t)(end - *cursor))
        need = (size_t)(end - *cursor);
    strings = *cursor + exall_fixed_size[type];
    entry->ed_Next = NULL;
    entry->ed_Name = strings;
    memcpy(strings, source->name, name_length);
    strings[name_length] = 0;
    if (type >= ED_TYPE)
        entry->ed_Type = source->info.directory_entry_type;
    if (type >= ED_SIZE)
    {
        /* ed_Size is unsigned: a 32-bit record saturates at its maximum. */
        if (type == ED_SIZE64 && source->info.size > INT32_MAX)
            entry->ed_Size = 0;
        else if (source->info.size > (uint64_t)UINT32_MAX)
            entry->ed_Size = UINT32_MAX;
        else
            entry->ed_Size = source->info.size;
    }
    if (type >= ED_PROTECTION)
        entry->ed_Prot = source->info.protection;
    if (type >= ED_DATE)
    {
        struct DateStamp date;

        unix_to_datestamp(epoch, source->info.modified_seconds,
            source->info.modified_nanoseconds, &date);
        entry->ed_Days = (ULONG)date.ds_Days;
        entry->ed_Mins = (ULONG)date.ds_Minute;
        entry->ed_Ticks = (ULONG)date.ds_Tick;
    }
    if (type >= ED_COMMENT)
    {
        entry->ed_Comment = strings + name_length + 1;
        memcpy(entry->ed_Comment, source->comment, source->comment_length);
        entry->ed_Comment[source->comment_length] = 0;
    }
    if (type >= ED_OWNER)
    {
        entry->ed_OwnerUID = source->info.owner_uid > UINT16_MAX
            ? 0 : (UWORD)source->info.owner_uid;
        entry->ed_OwnerGID = source->info.owner_gid > UINT16_MAX
            ? 0 : (UWORD)source->info.owner_gid;
    }
    if (type == ED_SIZE64)
        entry->ed_Size64 = source->info.size;
    if (*last != NULL)
        (*last)->ed_Next = entry;
    *last = entry;
    *cursor += need;
    return 1;
}

static int32_t fill_fib_name(UBYTE *destination, size_t capacity,
    const uint8_t *name, uint32_t length)
{
    if ((size_t)length + 1 > capacity || length > UINT8_MAX)
        return ERROR_OBJECT_TOO_LARGE;
    destination[0] = (UBYTE)length;
    if (length != 0)
        memcpy(destination + 1, name, length);
    if ((size_t)length + 1 < capacity)
        destination[length + 1] = 0;
    return 0;
}

/* dos/dos64.h positional transfer packets, for SDKs that do not name them */
#define AFSPLUS_ACTION_READ_AT64 2021
#define AFSPLUS_ACTION_WRITE_AT64 2022
#define AFSPLUS_ACTION_EXAMINE_NAME64 2023

/* dos/dos.h FIBEXTF_OBJECTKEY: fib_ObjectKey identifies the object. */
#define AFSPLUS_FIBEXTF_OBJECTKEY 2

static int32_t fill_fib(int64_t epoch, struct FileInfoBlock *fib, uint32_t wide,
    const struct AfsplusArosFileInfo *info, const uint8_t *name,
    const uint8_t *comment, uint32_t comment_length)
{
    int32_t error;

    memset(fib, 0, sizeof(*fib));
    error = fill_fib_name(fib->fib_FileName, sizeof(fib->fib_FileName),
        name, info->name_length);
    if (error == 0)
        error = fill_fib_name(fib->fib_Comment, sizeof(fib->fib_Comment),
            comment, comment_length);
    if (error != 0)
        return error;
    fib->fib_DiskKey = info->disk_key > (uint64_t)INTPTR_MAX
        ? INTPTR_MAX : (IPTR)info->disk_key;
    fib->fib_DirEntryType = (LONG)info->directory_entry_type;
    fib->fib_Protection = (LONG)info->protection;
    fib->fib_OwnerUID = info->owner_uid > UINT16_MAX
        ? 0 : (UWORD)info->owner_uid;
    fib->fib_OwnerGID = info->owner_gid > UINT16_MAX
        ? 0 : (UWORD)info->owner_gid;
    fib->fib_EntryType = (LONG)info->entry_type;
    fib->fib_Size = info->size > INT32_MAX
        ? (wide ? 0 : INT32_MAX) : (LONG)info->size;
    fib->fib_NumBlocks = info->blocks > INT32_MAX
        ? (wide ? 0 : INT32_MAX) : (LONG)info->blocks;
    if (wide)
    {
        fib->fib_Size64 = info->size;
        fib->fib_NumBlocks64 = info->blocks;
        /* The object's identity, for st_ino. fib_DiskKey holds the scan
           position. Written by offset: the handler also builds against
           SDKs whose FileInfoBlock does not name the field yet. */
        if (info->object_id != 0)
        {
            memcpy((uint8_t *)&fib->fib_Size64 + 16, &info->object_id,
                sizeof(info->object_id));
            fib->fib_ActExtFlags |= AFSPLUS_FIBEXTF_OBJECTKEY;
        }
    }
    unix_to_datestamp(epoch, info->modified_seconds, info->modified_nanoseconds,
        &fib->fib_Date);
    return 0;
}

static int32_t fill_packet_fib(int64_t epoch, LONG action, BPTR raw,
    const struct AfsplusArosFileInfo *info, const uint8_t *name,
    const uint8_t *comment, uint32_t comment_length)
{
    void *destination;

    if (raw == BNULL)
        return ERROR_INVALID_LOCK;
    destination = BADDR(raw);
    return fill_fib(epoch, (struct FileInfoBlock *)destination,
        action == ACTION_EXAMINE_OBJECT64 || action == ACTION_EXAMINE_NEXT64
            || action == ACTION_EXAMINE_FH64,
        info, name, comment, comment_length);
}

static void fill_info64(struct AfsplusArosPacketContext *context,
    struct InfoData64 *destination, const struct AfsplusArosDiskInfo *info)
{
    memset(destination, 0, sizeof(*destination));
    destination->id_DiskState = info->write_protected
        ? ID_WRITE_PROTECTED : ID_VALIDATED;
    destination->id_NumBlocks = info->total_blocks > INT32_MAX
        ? INT32_MAX : (LONG)info->total_blocks;
    destination->id_NumBlocksUsed = info->used_blocks > INT32_MAX
        ? INT32_MAX : (LONG)info->used_blocks;
    destination->id_NumBlocks64 = info->total_blocks;
    destination->id_NumBlocksUsed64 = info->used_blocks;
    destination->id_BytesPerBlock = info->bytes_per_block > INT32_MAX
        ? INT32_MAX : (LONG)info->bytes_per_block;
    destination->id_DiskType = (LONG)info->disk_type;
    destination->id_VolumeNode = context->volume_node;
    destination->id_InUse = info->in_use ? DOSTRUE : DOSFALSE;
}

static void fill_info32(struct AfsplusArosPacketContext *context,
    struct InfoData32 *destination, const struct AfsplusArosDiskInfo *info)
{
    memset(destination, 0, sizeof(*destination));
    destination->id_DiskState = info->write_protected
        ? ID_WRITE_PROTECTED : ID_VALIDATED;
    destination->id_NumBlocks = info->total_blocks > INT32_MAX
        ? INT32_MAX : (LONG)info->total_blocks;
    destination->id_NumBlocksUsed = info->used_blocks > INT32_MAX
        ? INT32_MAX : (LONG)info->used_blocks;
    destination->id_BytesPerBlock = info->bytes_per_block > INT32_MAX
        ? INT32_MAX : (LONG)info->bytes_per_block;
    destination->id_DiskType = (LONG)info->disk_type;
    destination->id_VolumeNode = context->volume_node;
    destination->id_InUse = info->in_use ? DOSTRUE : DOSFALSE;
}

static int32_t fill_packet_info(struct AfsplusArosPacketContext *context,
    LONG action, BPTR raw, const struct AfsplusArosDiskInfo *info)
{
    void *destination;

    if (raw == BNULL)
        return ERROR_INVALID_LOCK;
    destination = BADDR(raw);
    if (action == ACTION_INFO64)
        fill_info64(context, (struct InfoData64 *)destination, info);
    else
        fill_info32(context, (struct InfoData32 *)destination, info);
    return 0;
}

static int32_t add_offset(uint64_t base, int64_t offset, uint64_t *result)
{
    uint64_t magnitude;

    if (offset < 0)
    {
        magnitude = (uint64_t)(-(offset + 1)) + 1;
        if (magnitude > base)
            return ERROR_SEEK_ERROR;
        *result = base - magnitude;
    }
    else
    {
        magnitude = (uint64_t)offset;
        if (magnitude > UINT64_MAX - base)
            return ERROR_OBJECT_TOO_LARGE;
        *result = base + magnitude;
    }
    return 0;
}

static int32_t prospective_size(struct AfsplusArosPacketContext *context,
    uint64_t file, int64_t offset, uint32_t mode, uint64_t *size)
{
    uint64_t base;
    int32_t error;

    if (mode == AFSPLUS_AROS_SEEK_BEGINNING)
        base = 0;
    else if (mode == AFSPLUS_AROS_SEEK_CURRENT)
    {
        error = afsplus_aros_file_position(context->filesystem, file, &base);
        if (error != 0)
            return error;
    }
    else
    {
        error = afsplus_aros_file_size(context->filesystem, file, &base);
        if (error != 0)
            return error;
    }
    return add_offset(base, offset, size);
}

#if (__WORDSIZE != 64)
static uint32_t is_packet64_action(LONG action)
{
    return action == ACTION_CHANGE_FILE_POSITION64
        || action == ACTION_GET_FILE_POSITION64
        || action == ACTION_CHANGE_FILE_SIZE64
        || action == ACTION_GET_FILE_SIZE64;
}
#endif

static void store_packet_result(struct DosPacket *packet, SIPTR result,
    int64_t result64, int32_t error, uint32_t packet64)
{
#if (__WORDSIZE != 64)
    if (packet64)
    {
        struct DosPacket64 *wide = (struct DosPacket64 *)packet;
        wide->dp_Res1 = (QUAD)result64;
        wide->dp_Res2 = (ULONG)error;
        return;
    }
#else
    (void)result64;
    (void)packet64;
#endif
    packet->dp_Res1 = result;
    packet->dp_Res2 = error;
}

static struct AfsplusExtPacketCount *count_slot(
    struct AfsplusArosCountTable *table, int32_t key)
{
    uint32_t index;

    for (index = 0; index < table->used; index++)
        if (table->slots[index].key == key)
            return &table->slots[index];
    if (table->used < AFSPLUS_AROS_COUNT_KEYS)
    {
        table->slots[table->used].key = key;
        return &table->slots[table->used++];
    }
    table->overflowed = 1;
    table->slots[AFSPLUS_AROS_COUNT_KEYS].key = AFSPLUS_EXT_COUNT_OTHER;
    return &table->slots[AFSPLUS_AROS_COUNT_KEYS];
}

/* One answered packet. A deferred packet is counted when it is answered. */
static void count_packet(struct AfsplusArosPacketContext *context,
    int32_t action, int32_t error)
{
    struct AfsplusExtPacketCount *slot = count_slot(&context->by_action,
        action);

    slot->count++;
    if (error != 0)
    {
        slot->failed++;
        slot = count_slot(&context->by_error, error);
        slot->count++;
        slot->failed++;
    }
}

/* Stores the result of the deferred packet at index, removes it keeping the
 * order of the others, and hands it back. */
static void complete_parked(struct AfsplusArosPacketContext *context,
    uint32_t index, int32_t error)
{
    struct AfsplusArosParked done = context->parked[index];

    context->parked_count--;
    for (; index < context->parked_count; index++)
        context->parked[index] = context->parked[index + 1];
    store_packet_result(done.packet, error == 0 ? DOSTRUE : DOSFALSE,
        error == 0 ? DOSTRUE : DOSFALSE, error, done.packet64);
    count_packet(context, done.packet->dp_Type, error);
    context->complete(context->callback_context, done.packet);
}

/* Oldest first. A range still taken keeps its place; any other answer ends
 * the wait with that answer. */
static void retry_parked(struct AfsplusArosPacketContext *context)
{
    uint32_t index = 0;

    while (index < context->parked_count)
    {
        struct AfsplusArosParked *entry = &context->parked[index];
        int32_t error = afsplus_aros_lock_record(context->filesystem,
            entry->file->id, entry->offset, entry->length, entry->exclusive);

        if (error == ERROR_LOCK_COLLISION)
            index++;
        else
            complete_parked(context, index, error);
    }
}

/* A file that closes takes its own waiting packets with it. */
static void fail_parked_of(struct AfsplusArosPacketContext *context,
    const struct AfsplusArosNativeFile *file, int32_t error)
{
    uint32_t index = 0;

    while (index < context->parked_count)
    {
        if (file == NULL || context->parked[index].file == file)
            complete_parked(context, index, error);
        else
            index++;
    }
}

uint32_t afsplus_aros_packet_waiting(
    const struct AfsplusArosPacketContext *context)
{
    return context != NULL ? context->parked_count : 0;
}

void afsplus_aros_packet_elapsed(struct AfsplusArosPacketContext *context,
    uint32_t ticks)
{
    uint32_t index = 0;

    if (context == NULL)
        return;
    while (index < context->parked_count)
    {
        if (context->parked[index].remaining_ticks <= ticks)
            complete_parked(context, index, ERROR_LOCK_TIMEOUT);
        else
            context->parked[index++].remaining_ticks -= ticks;
    }
}

int32_t afsplus_aros_packet_create(
    const struct AfsplusArosPacketConfig *config,
    struct AfsplusArosPacketContext **output)
{
    struct AfsplusArosPacketContext *context;

    if (config == NULL || output == NULL)
        return ERROR_BAD_NUMBER;
    *output = NULL;
    if (config->abi_version != AFSPLUS_AROS_PACKET_ABI_VERSION
        || config->struct_size != sizeof(*config)
        || (config->filesystem == NULL && config->format == NULL)
        || config->allocate == NULL
        || config->free == NULL)
        return ERROR_BAD_NUMBER;
    context = config->allocate(config->callback_context, sizeof(*context));
    if (context == NULL)
        return ERROR_NO_FREE_STORE;
    memset(context, 0, sizeof(*context));
    context->filesystem = config->filesystem;
    context->handler_port = config->handler_port;
    context->volume_node = config->volume_node;
    context->callback_context = config->callback_context;
    context->allocate = config->allocate;
    context->free = config->free;
    context->now = config->now;
    context->minutes_west = config->minutes_west;
    context->notify = config->notify;
    context->relabel = config->relabel;
    context->complete = config->complete;
    context->trace_take = config->trace_take;
    context->format = config->format;
    context->authorize_backup = config->authorize_backup;
    context->authorize_restore = config->authorize_restore;
    {
        struct AfsplusArosInterface interface;

        memset(&interface, 0, sizeof(interface));
        interface.struct_size = sizeof(interface);
        if (afsplus_aros_interface(&interface) != 0
            || interface.abi_version != AFSPLUS_AROS_ABI_VERSION
            || (interface.groups & AFSPLUS_AROS_GROUP_BASE) == 0)
        {
            config->free(config->callback_context, context, sizeof(*context));
            return ERROR_BAD_NUMBER;
        }
        context->groups = interface.groups;
        context->revision = interface.interface_revision;
    }
    *output = context;
    return 0;
}

static void free_notify_node(struct AfsplusArosPacketContext *context,
    struct AfsplusArosNativeNotify *node)
{
    if (node->reserved != NULL && !node->in_flight)
        context->free(context->callback_context, node->reserved,
            node->reserved->nm_ExecMessage.mn_Length);
    context->free(context->callback_context, node, sizeof(*node));
}

int32_t afsplus_aros_packet_destroy(
    struct AfsplusArosPacketContext *context)
{
    int32_t first_error = 0;

    if (context == NULL)
        return ERROR_BAD_NUMBER;
    fail_parked_of(context, NULL, ERROR_DEVICE_NOT_MOUNTED);
    while (context->files != NULL)
    {
        struct AfsplusArosNativeFile *file = context->files;
        int32_t error = 0;
        int32_t close_error;

        /* A dismount is a durability point of ADR-121, and this is the
         * dismount path: the context goes away with files still open, so
         * their writes are made durable here rather than left to a caller
         * that may free the mount next. */
        if (file->writable)
            error = afsplus_aros_fsync(context->filesystem, file->id);
        close_error = afsplus_aros_close(context->filesystem, file->id);
        if (error == 0)
            error = close_error;
        if (first_error == 0)
            first_error = error;
        unlink_file(context, file);
    }
    while (context->locks != NULL)
    {
        struct AfsplusArosNativeLock *lock = context->locks;
        int32_t error = afsplus_aros_free_lock(context->filesystem, lock->id);
        if (first_error == 0)
            first_error = error;
        unlink_lock(context, lock);
    }
    while (context->notifies != NULL)
    {
        struct AfsplusArosNativeNotify *node = context->notifies;

        context->notifies = node->next;
        /* EndNotify skips a request without a handler instead of sending a
         * packet to a port that is gone. */
        if (node->request != NULL)
        {
            node->request->nr_Handler = NULL;
            node->request->nr_Flags &= ~(NRF_MAGIC | NRF_SUBTREE_ACTIVE);
        }
        (void)afsplus_aros_watch_remove(context->filesystem, node->watch);
        free_notify_node(context, node);
    }
    {
        AfsplusArosPacketFree free_callback = context->free;
        void *callback_context = context->callback_context;
        free_callback(callback_context, context, sizeof(*context));
    }
    return first_error;
}

static struct AfsplusArosNativeNotify *notify_node(
    const struct AfsplusArosPacketContext *context,
    const struct NotifyRequest *request)
{
    struct AfsplusArosNativeNotify *node;

    if (context == NULL || request == NULL)
        return NULL;
    for (node = context->notifies; node != NULL; node = node->next)
        if (node->request == request)
            return node;
    return NULL;
}

uint32_t afsplus_aros_packet_notify_registered(
    const struct AfsplusArosPacketContext *context,
    const struct NotifyRequest *request)
{
    return notify_node(context, request) != NULL;
}

struct NotifyMessage *afsplus_aros_packet_notify_take(
    struct AfsplusArosPacketContext *context, struct NotifyRequest *request)
{
    struct AfsplusArosNativeNotify *node = notify_node(context, request);
    struct NotifyMessage *message;
    size_t size = sizeof(*message);

    if (node == NULL || !(request->nr_Flags & NRF_SEND_MESSAGE))
        return NULL;
    if (node->in_flight)
    {
        request->nr_Flags |= NRF_MAGIC;
        return NULL;
    }
    message = node->reserved;
    if (message != NULL)
    {
        node->in_flight = 1;
        size = message->nm_ExecMessage.mn_Length;
    }
    else
    {
        message = context->allocate(context->callback_context, size);
        if (message == NULL)
            return NULL;
    }
    memset(message, 0, size);
    message->nm_ExecMessage.mn_Length = (UWORD)size;
    message->nm_Class = NOTIFY_CLASS;
    message->nm_Code = NOTIFY_CODE;
    message->nm_NReq = request;
    message->nm_DoNotTouch = (uint32_t)node->watch;
    message->nm_DoNotTouch2 = (uint32_t)(node->watch >> 32);
    if (size == sizeof(struct NotifySubtreeMessage))
    {
        struct NotifySubtreeMessage *event = (struct NotifySubtreeMessage *)message;
        uint32_t length = 0;

        if ((request->nr_Flags & NRF_MAGIC) != 0
            || afsplus_aros_subtree_path(context->filesystem, node->watch,
                event->nsm_Name, sizeof(event->nsm_Name) - 1, &length) != 0
            || length == 0 || length >= sizeof(event->nsm_Name))
        {
            event->nsm_Flags = NSMF_RESCAN;
            event->nsm_Name[0] = 0;
        }
        else
            event->nsm_Length = (UWORD)length;
    }
    request->nr_Flags &= ~NRF_MAGIC;
    request->nr_MsgCount++;
    return message;
}

uint32_t afsplus_aros_packet_notify_return(
    struct AfsplusArosPacketContext *context, struct NotifyMessage *message)
{
    struct NotifyRequest *request = message->nm_NReq;
    struct AfsplusArosNativeNotify *node = notify_node(context, request);

    /* A reused request address does not identify a registration. Check the
     * full monotonic watch identifier before touching application memory. */
    if (node == NULL || (uint32_t)message->nm_DoNotTouch != (uint32_t)node->watch
        || (uint32_t)message->nm_DoNotTouch2 != (uint32_t)(node->watch >> 32)
        || (node->reserved != NULL && node->reserved != message))
        return 0;
    if (request->nr_MsgCount > 0)
        request->nr_MsgCount--;
    if (node->reserved == NULL)
        return 0;
    node->in_flight = 0;
    if (request->nr_Flags & NRF_MAGIC)
        context->notify(context->callback_context, request);
    return 1;
}

void afsplus_aros_packet_media_removed(struct AfsplusArosPacketContext *context)
{
    context->media_removed = 1;
}

uint32_t afsplus_aros_packet_should_quit(
    const struct AfsplusArosPacketContext *context)
{
    return context != NULL ? context->quit : 0;
}

void afsplus_aros_packet_set_complete(
    struct AfsplusArosPacketContext *context,
    AfsplusArosPacketComplete complete)
{
    if (context != NULL)
        context->complete = complete;
}

void afsplus_aros_packet_set_commit_policy(
    struct AfsplusArosPacketContext *context, uint32_t policy,
    uint32_t seconds, uint32_t late)
{
    if (context == NULL)
        return;
    context->commit.struct_size = sizeof(context->commit);
    context->commit.policy = policy;
    context->commit.seconds = seconds;
    context->commit.late = late;
}

static uint32_t has_notify_request(
    const struct AfsplusArosPacketContext *context)
{
    const struct AfsplusArosNativeNotify *node;

    for (node = context->notifies; node != NULL; node = node->next)
        if (node->request != NULL)
            return 1;
    return 0;
}

/* The extension watch of this identifier; a NotifyRequest's is not one. */
static struct AfsplusArosNativeNotify **extension_watch(
    struct AfsplusArosPacketContext *context, uint64_t watch)
{
    struct AfsplusArosNativeNotify **link;

    for (link = &context->notifies; *link != NULL; link = &(*link)->next)
        if ((*link)->request == NULL && (*link)->watch == watch)
            return link;
    return NULL;
}

/* Turns the watches that fired during this packet into deliveries. The
 * filesystem coalesces per watch, so one packet yields at most one delivery
 * per request. */
static void deliver_notifications(struct AfsplusArosPacketContext *context)
{
    uint64_t fired[16];
    uint32_t count;
    uint32_t i;

    if (context->notifies == NULL)
        return;
    do
    {
        count = 0;
        if (afsplus_aros_watch_drain(context->filesystem, fired,
                (uint32_t)(sizeof(fired) / sizeof(fired[0])), &count) != 0)
            return;
        for (i = 0; i < count; i++)
        {
            struct AfsplusArosNativeNotify *node;

            for (node = context->notifies; node != NULL; node = node->next)
                if (node->watch == fired[i])
                {
                    if (node->request == NULL)
                        node->fired = 1;
                    else if (context->notify != NULL)
                        context->notify(context->callback_context,
                            node->request);
                    break;
                }
        }
    } while (count == sizeof(fired) / sizeof(fired[0]));
}

/* The report structs an extension request can ask for. */
union AfsplusExtReport {
    uint32_t struct_size;
    struct AfsplusExtCommitPolicy commit;
    struct AfsplusArosCapabilities capabilities;
    struct AfsplusArosCounters counters;
    struct AfsplusArosHealth health;
    struct AfsplusArosStat stat;
    struct AfsplusArosTraceCounters trace;
};

/* A report struct in a caller buffer declares its own size in its first
 * field. That field is application memory and is read exactly once: the
 * entry point fills a local struct of the size read here, never the caller's
 * buffer, so a size that changes afterwards cannot move a write. */
static int32_t report_begin(const struct AfsplusExtRequest *request,
    uint32_t known, union AfsplusExtReport *local)
{
    uint32_t declared;

    if (request->buffer == NULL || request->buffer_size < sizeof(declared))
        return ERROR_BAD_NUMBER;
    memcpy(&declared, request->buffer, sizeof(declared));
    if (declared > request->buffer_size)
        return ERROR_BAD_NUMBER;
    memset(local, 0, sizeof(*local));
    local->struct_size = declared < known ? declared : known;
    return 0;
}

/* The entry point stored how much it filled, never more than it was given. */
static void report_end(const struct AfsplusExtRequest *request,
    const union AfsplusExtReport *local)
{
    memcpy(request->buffer, local, local->struct_size);
}

static int32_t extension_file(struct AfsplusArosPacketContext *context,
    uint64_t object, uint32_t writable, uint64_t *id)
{
    struct AfsplusArosNativeFile *file;

    if (object > (uint64_t)UINTPTR_MAX)
        return ERROR_INVALID_LOCK;
    file = find_file(context, (BPTR)(uintptr_t)object);
    if (file == NULL)
        return ERROR_INVALID_LOCK;
    /* The answer ACTION_WRITE gives on a handle opened for reading. */
    if (writable && !file->writable)
        return ERROR_DISK_WRITE_PROTECTED;
    *id = file->id;
    return 0;
}

static int32_t extension_lock(struct AfsplusArosPacketContext *context,
    uint64_t object, uint64_t *id)
{
    if (object > (uint64_t)UINTPTR_MAX)
        return ERROR_INVALID_LOCK;
    return lock_id(context, (BPTR)(uintptr_t)object, id);
}

/* The length is the sender's claim about its own memory; it is bounded by
 * what a name can be before one byte is read. */
static int32_t extension_name(const uint8_t *name, uint32_t length)
{
    if (length > AFSPLUS_EXT_NAME_MAX)
        return ERROR_INVALID_COMPONENT_NAME;
    return length != 0 && name == NULL ? ERROR_BAD_NUMBER : 0;
}

/* The task that sent the packet, as the authority callbacks see it; it owns
 * the snapshot readers and directories it opens. Zero when none is named. */
static uint64_t packet_owner(const struct DosPacket *packet)
{
    const struct MsgPort *port = packet->dp_Port;
    if (port == NULL || (port->mp_Flags & PF_ACTION) != PA_SIGNAL)
        return 0;
    return (uint64_t)(uintptr_t)port->mp_SigTask;
}

/* One operation on the handler's own copy of the request. */
static int32_t run_extension(struct AfsplusArosPacketContext *context,
    struct AfsplusExtRequest *request, uint64_t owner)
{
    union AfsplusExtReport report;
    uint64_t first = 0;
    uint64_t second = 0;
    int64_t seconds = 0;
    uint32_t nanoseconds = 0;
    int32_t error;

    switch (request->operation)
    {
    case AFSPLUS_EXT_INTERFACE:
        request->output_count = context->revision;
        request->output_flags = AFSPLUS_AROS_PACKET_ABI_VERSION;
        request->output_value = context->groups;
        return 0;
    case AFSPLUS_EXT_CAPABILITIES:
        error = require_group(context, AFSPLUS_AROS_GROUP_INTERFACE_QUERY);
        if (error == 0)
            error = report_begin(request, sizeof(report.capabilities),
                &report);
        if (error == 0)
            error = afsplus_aros_capabilities(context->filesystem,
                &report.capabilities);
        if (error == 0)
            report_end(request, &report);
        return error;
    case AFSPLUS_EXT_READ_AT:
    case AFSPLUS_EXT_WRITE_AT:
    {
        uint32_t writing = request->operation == AFSPLUS_EXT_WRITE_AT;

        error = require_group(context, AFSPLUS_AROS_GROUP_API_V2);
        if (error == 0)
            error = extension_file(context, request->object[0], writing,
                &first);
        if (error == 0 && request->buffer_size != 0
            && request->buffer == NULL)
            error = ERROR_BAD_NUMBER;
        if (error == 0 && writing)
            error = packet_now(context, &seconds, &nanoseconds);
        if (error == 0 && writing)
            error = afsplus_aros_write_at(context->filesystem, first,
                request->offset[0], (const uint8_t *)request->buffer,
                request->buffer_size, seconds, nanoseconds,
                &request->output_count);
        else if (error == 0)
            error = afsplus_aros_read_at(context->filesystem, first,
                request->offset[0], (uint8_t *)request->buffer,
                request->buffer_size, &request->output_count);
        return error;
    }
    case AFSPLUS_EXT_CLONE_FILE:
        error = require_group(context, AFSPLUS_AROS_GROUP_API_V2);
        if (error == 0 && request->object[0] == 0)
            error = ERROR_INVALID_LOCK;
        if (error == 0)
            error = extension_lock(context, request->object[0], &first);
        if (error == 0)
            error = extension_lock(context, request->object[1], &second);
        if (error == 0)
            error = extension_name(request->name1, request->name_length[1]);
        if (error == 0)
            error = packet_now(context, &seconds, &nanoseconds);
        if (error == 0)
            error = afsplus_aros_clone_file(context->filesystem, first,
                second, request->name1, request->name_length[1], seconds,
                nanoseconds);
        return error;
    case AFSPLUS_EXT_CLONE_RANGE:
        error = require_group(context, AFSPLUS_AROS_GROUP_API_V2);
        if (error == 0)
            error = extension_file(context, request->object[0], 0, &first);
        if (error == 0)
            error = extension_file(context, request->object[1], 1, &second);
        if (error == 0)
            error = packet_now(context, &seconds, &nanoseconds);
        if (error == 0)
            error = afsplus_aros_clone_range(context->filesystem, first,
                request->offset[0], second, request->offset[1],
                request->length, seconds, nanoseconds);
        return error;
    case AFSPLUS_EXT_PREALLOCATE:
        error = require_group(context, AFSPLUS_AROS_GROUP_API_V2);
        if (error == 0)
            error = extension_file(context, request->object[0], 1, &first);
        if (error == 0)
            error = packet_now(context, &seconds, &nanoseconds);
        if (error == 0)
            error = afsplus_aros_preallocate(context->filesystem, first,
                request->offset[0], request->length, seconds, nanoseconds);
        return error;
    case AFSPLUS_EXT_REPLACE:
        error = require_group(context, AFSPLUS_AROS_GROUP_API_V2);
        if (error == 0)
            error = extension_lock(context, request->object[0], &first);
        if (error == 0)
            error = extension_lock(context, request->object[1], &second);
        if (error == 0)
            error = extension_name(request->name0, request->name_length[0]);
        if (error == 0)
            error = extension_name(request->name1, request->name_length[1]);
        if (error == 0)
            error = packet_now(context, &seconds, &nanoseconds);
        if (error == 0)
            error = afsplus_aros_replace(context->filesystem, first,
                request->name0, request->name_length[0], second,
                request->name1, request->name_length[1], seconds,
                nanoseconds);
        return error;
    case AFSPLUS_EXT_ADVISE:
        error = require_group(context, AFSPLUS_AROS_GROUP_API_V2);
        if (error == 0)
            error = extension_file(context, request->object[0], 0, &first);
        if (error == 0)
            error = afsplus_aros_advise(context->filesystem, first,
                request->offset[0], request->length, request->flags,
                &request->output_flags);
        return error;
    case AFSPLUS_EXT_INFO_JSON:
    {
        uint32_t required = 0;

        error = require_group(context, AFSPLUS_AROS_GROUP_MANAGE);
        if (error == 0 && request->buffer_size != 0
            && request->buffer == NULL)
            error = ERROR_BAD_NUMBER;
        if (error == 0)
            error = afsplus_aros_info_json(context->filesystem,
                (uint8_t *)request->buffer, request->buffer_size, &required);
        request->output_value = required;
        return error;
    }
    case AFSPLUS_EXT_COUNTERS:
        error = require_group(context, AFSPLUS_AROS_GROUP_COUNTERS);
        if (error == 0)
            error = report_begin(request, sizeof(report.counters), &report);
        if (error == 0)
            error = afsplus_aros_counters(context->filesystem,
                &report.counters);
        if (error == 0)
            report_end(request, &report);
        return error;
    case AFSPLUS_EXT_HEALTH:
        error = require_group(context, AFSPLUS_AROS_GROUP_OBSERVE);
        if (error == 0)
            error = report_begin(request, sizeof(report.health), &report);
        if (error == 0)
            error = afsplus_aros_health(context->filesystem, &report.health);
        if (error == 0)
            report_end(request, &report);
        return error;
    case AFSPLUS_EXT_EXTENT_MAP:
    {
        uint32_t complete = 0;
        /* A larger buffer is a caller's convenience, not an error. */
        uint32_t capacity = request->buffer_size
            / (uint32_t)sizeof(struct AfsplusArosExtent);

        if (capacity > AFSPLUS_EXT_EXTENTS_MAX)
            capacity = AFSPLUS_EXT_EXTENTS_MAX;
        error = require_group(context, AFSPLUS_AROS_GROUP_EXTENT_MAP);
        if (error == 0)
            error = extension_file(context, request->object[0], 0, &first);
        if (error == 0 && request->buffer_size != 0
            && request->buffer == NULL)
            error = ERROR_BAD_NUMBER;
        if (error == 0)
            error = afsplus_aros_extent_map(context->filesystem, first,
                request->offset[0], request->length,
                (struct AfsplusArosExtent *)request->buffer, capacity,
                &request->output_count, &complete, &request->output_value);
        request->output_flags = complete;
        return error;
    }
    case AFSPLUS_EXT_LOOKUP_ID:
        error = require_group(context, AFSPLUS_AROS_GROUP_OBJECT_IDS);
        if (error == 0)
            error = extension_lock(context, request->object[0], &first);
        if (error == 0)
            error = extension_name(request->name0, request->name_length[0]);
        if (error == 0)
            error = afsplus_aros_lookup_id(context->filesystem, first,
                request->name0, request->name_length[0],
                &request->output_value);
        return error;
    case AFSPLUS_EXT_STAT_ID:
        error = require_group(context, AFSPLUS_AROS_GROUP_OBJECT_IDS);
        if (error == 0)
            error = report_begin(request, sizeof(report.stat), &report);
        if (error == 0)
            error = afsplus_aros_stat_id(context->filesystem,
                request->offset[0], &report.stat);
        if (error == 0)
            report_end(request, &report);
        return error;
    case AFSPLUS_EXT_GET_ATTRIBUTE:
    case AFSPLUS_EXT_LIST_ATTRIBUTES:
    {
        uint32_t required = 0;

        error = require_group(context, AFSPLUS_AROS_GROUP_ATTRIBUTES);
        if (error == 0)
            error = extension_lock(context, request->object[0], &first);
        if (error == 0)
            error = extension_name(request->name0, request->name_length[0]);
        if (error == 0
            && request->operation == AFSPLUS_EXT_GET_ATTRIBUTE)
            error = extension_name(request->name1, request->name_length[1]);
        if (error == 0 && request->buffer_size != 0
            && request->buffer == NULL)
            error = ERROR_BAD_NUMBER;
        if (error == 0 && request->operation == AFSPLUS_EXT_GET_ATTRIBUTE)
            error = afsplus_aros_get_attribute(context->filesystem, first,
                request->name0, request->name_length[0], request->name1,
                request->name_length[1], (uint8_t *)request->buffer,
                request->buffer_size, &required);
        else if (error == 0)
            error = afsplus_aros_list_attributes(context->filesystem, first,
                request->name0, request->name_length[0],
                (uint8_t *)request->buffer, request->buffer_size, &required);
        request->output_value = required;
        return error;
    }
    case AFSPLUS_EXT_SET_ATTRIBUTE:
        error = require_group(context, AFSPLUS_AROS_GROUP_ATTRIBUTES);
        if (error == 0)
            error = extension_lock(context, request->object[0], &first);
        if (error == 0)
            error = extension_name(request->name0, request->name_length[0]);
        if (error == 0)
            error = extension_name(request->name1, request->name_length[1]);
        if (error == 0 && request->buffer_size != 0
            && request->buffer == NULL)
            error = ERROR_BAD_NUMBER;
        if (error == 0)
            error = packet_now(context, &seconds, &nanoseconds);
        if (error == 0)
            error = afsplus_aros_set_attribute(context->filesystem, first,
                request->name0, request->name_length[0], request->name1,
                request->name_length[1], (const uint8_t *)request->buffer,
                request->buffer_size, request->flags, seconds, nanoseconds);
        return error;
    case AFSPLUS_EXT_WATCH_ADD:
    {
        struct AfsplusArosNativeNotify *node = NULL;

        error = require_group(context, AFSPLUS_AROS_GROUP_NOTIFY);
        if (error == 0)
            error = extension_lock(context, request->object[0], &first);
        if (error == 0)
            error = extension_name(request->name0, request->name_length[0]);
        if (error == 0)
        {
            node = context->allocate(context->callback_context,
                sizeof(*node));
            if (node == NULL)
                error = ERROR_NO_FREE_STORE;
        }
        if (error == 0)
            error = afsplus_aros_watch_add(context->filesystem, first,
                request->name0, request->name_length[0], &node->watch);
        if (error != 0)
        {
            if (node != NULL)
                context->free(context->callback_context, node,
                    sizeof(*node));
            return error;
        }
        node->request = NULL;
        node->reserved = NULL;
        node->in_flight = 0;
        node->fired = 0;
        node->next = context->notifies;
        context->notifies = node;
        request->output_value = node->watch;
        return 0;
    }
    case AFSPLUS_EXT_WATCH_TAKE:
    {
        struct AfsplusArosNativeNotify **link;

        error = require_group(context, AFSPLUS_AROS_GROUP_NOTIFY);
        if (error != 0)
            return error;
        /* What fired since the last packet reaches the flag first. */
        deliver_notifications(context);
        link = extension_watch(context, request->offset[0]);
        if (link == NULL)
            return ERROR_OBJECT_NOT_FOUND;
        request->output_flags = (*link)->fired;
        (*link)->fired = 0;
        return 0;
    }
    case AFSPLUS_EXT_WATCH_REMOVE:
    {
        struct AfsplusArosNativeNotify **link;
        struct AfsplusArosNativeNotify *node;

        error = require_group(context, AFSPLUS_AROS_GROUP_NOTIFY);
        if (error != 0)
            return error;
        link = extension_watch(context, request->offset[0]);
        if (link == NULL)
            return ERROR_OBJECT_NOT_FOUND;
        node = *link;
        *link = node->next;
        error = afsplus_aros_watch_remove(context->filesystem, node->watch);
        context->free(context->callback_context, node, sizeof(*node));
        return error;
    }
    case AFSPLUS_EXT_DIR_OPEN:
        error = require_group(context, AFSPLUS_AROS_GROUP_OBJECT_IDS);
        if (error == 0)
            error = extension_lock(context, request->object[0], &first);
        if (error == 0)
            error = afsplus_aros_dir_open(context->filesystem, first,
                &request->output_value);
        return error;
    case AFSPLUS_EXT_DIR_READ:
    {
        uint32_t eof = 0;
        uint32_t limit = request->length > UINT32_MAX
            ? UINT32_MAX : (uint32_t)request->length;

        error = require_group(context, AFSPLUS_AROS_GROUP_OBJECT_IDS);
        if (error == 0 && request->buffer == NULL)
            error = ERROR_BAD_NUMBER;
        if (error == 0)
            error = afsplus_aros_dir_read(context->filesystem,
                request->offset[0], (uint8_t *)request->buffer,
                request->buffer_size, limit, &request->output_count, &eof);
        request->output_flags = eof;
        return error;
    }
    case AFSPLUS_EXT_DIR_CLOSE:
        error = require_group(context, AFSPLUS_AROS_GROUP_OBJECT_IDS);
        if (error == 0)
            error = afsplus_aros_dir_close(context->filesystem,
                request->offset[0]);
        return error;
    case AFSPLUS_EXT_HEALTH_EVENTS:
    {
        uint32_t capacity = request->buffer_size
            / (uint32_t)sizeof(struct AfsplusArosHealthEvent);
        struct AfsplusArosHealth health;

        error = require_group(context, AFSPLUS_AROS_GROUP_OBSERVE);
        if (error == 0 && capacity != 0 && request->buffer == NULL)
            error = ERROR_BAD_NUMBER;
        if (error == 0)
            error = afsplus_aros_health_events(context->filesystem,
                (struct AfsplusArosHealthEvent *)request->buffer, capacity,
                &request->output_count);
        /* Events the ring lost since mount: a caller that only reads what
         * it is handed would never learn that anything is missing. */
        if (error == 0)
        {
            memset(&health, 0, sizeof(health));
            health.struct_size = sizeof(health);
            if (afsplus_aros_health(context->filesystem, &health) == 0)
                request->output_value = health.events_dropped;
        }
        return error;
    }
    case AFSPLUS_EXT_TRACE_EVENTS:
    {
        uint32_t capacity = request->buffer_size
            / (uint32_t)sizeof(struct afsp_trace_event);
        uint64_t dropped = 0;

        error = require_group(context, AFSPLUS_AROS_GROUP_OBSERVE);
        if (error == 0 && context->trace_take == NULL)
            error = ERROR_NOT_IMPLEMENTED;
        if (error == 0 && capacity != 0 && request->buffer == NULL)
            error = ERROR_BAD_NUMBER;
        if (error != 0)
            return error;
        request->output_count = context->trace_take(context->callback_context,
            (struct afsp_trace_event *)request->buffer, capacity, &dropped);
        request->output_value = dropped;
        return 0;
    }
    case AFSPLUS_EXT_SNAPSHOT_CREATE:
    case AFSPLUS_EXT_SNAPSHOT_DELETE:
        error = require_group(context, AFSPLUS_AROS_GROUP_SNAPSHOTS);
        if (error == 0) error = packet_now(context, &seconds, &nanoseconds);
        if (error != 0) return error;
        if (request->operation == AFSPLUS_EXT_SNAPSHOT_CREATE)
            return afsplus_aros_snapshot_create(context->filesystem, seconds,
                nanoseconds, &request->output_value);
        return afsplus_aros_snapshot_delete(context->filesystem,
            request->object[0], seconds, nanoseconds);
    case AFSPLUS_EXT_SNAPSHOT_LIST:
        error = require_group(context, AFSPLUS_AROS_GROUP_SNAPSHOTS);
        if (error != 0) return error;
        if (request->length == 0 || request->length > 64) return ERROR_BAD_NUMBER;
        if (request->buffer == NULL) return ERROR_BAD_NUMBER;
        return afsplus_aros_snapshot_list(context->filesystem, request->offset[0],
            request->buffer, request->buffer_size, (uint32_t)request->length,
            &request->output_count, &request->output_value);
    case AFSPLUS_EXT_SNAPSHOT_OPEN:
        error = require_group(context, AFSPLUS_AROS_GROUP_SNAPSHOTS);
        if (error != 0) return error;
        return afsplus_aros_snapshot_open(context->filesystem, request->object[0],
            owner, &request->output_value);
    case AFSPLUS_EXT_SNAPSHOT_CLOSE:
        /* No authority: the opener closes after a revocation. */
        return afsplus_aros_snapshot_close(context->filesystem, request->offset[0],
            owner);
    case AFSPLUS_EXT_SNAPSHOT_LOOKUP:
        error = require_group(context, AFSPLUS_AROS_GROUP_SNAPSHOTS);
        if (error != 0) return error;
        error = extension_name(request->name0, request->name_length[0]);
        if (error != 0) return error;
        return afsplus_aros_snapshot_lookup(context->filesystem, request->offset[0],
            request->object[0], request->name0, request->name_length[0],
            owner, &request->output_value);
    case AFSPLUS_EXT_SNAPSHOT_READ:
        error = require_group(context, AFSPLUS_AROS_GROUP_SNAPSHOTS);
        if (error != 0) return error;
        if (request->buffer == NULL && request->buffer_size != 0) return ERROR_BAD_NUMBER;
        return afsplus_aros_snapshot_read(context->filesystem, request->offset[0],
            request->object[0], request->offset[1], request->buffer,
            request->buffer_size, owner, &request->output_count);
    case AFSPLUS_EXT_SNAPSHOT_STAT:
        error = require_group(context, AFSPLUS_AROS_GROUP_SNAPSHOTS);
        if (error == 0) error = report_begin(request, sizeof(report.stat), &report);
        if (error == 0) error = afsplus_aros_snapshot_stat(context->filesystem,
            request->offset[0], request->object[0], owner, &report.stat);
        if (error == 0) report_end(request, &report);
        return error;
    case AFSPLUS_EXT_SNAPSHOT_DIR_OPEN:
        error = require_group(context, AFSPLUS_AROS_GROUP_SNAPSHOTS);
        if (error != 0) return error;
        return afsplus_aros_snapshot_dir_open(context->filesystem,
            request->offset[0], request->object[0], owner, &request->output_value);
    case AFSPLUS_EXT_SNAPSHOT_DIR_READ:
        error = require_group(context, AFSPLUS_AROS_GROUP_SNAPSHOTS);
        if (error != 0) return error;
        if (request->length == 0 || request->length > 64) return ERROR_BAD_NUMBER;
        if (request->buffer == NULL) return ERROR_BAD_NUMBER;
        return afsplus_aros_snapshot_dir_read(context->filesystem,
            request->offset[0], request->buffer, request->buffer_size,
            (uint32_t)request->length, owner, &request->output_count,
            &request->output_flags);
    case AFSPLUS_EXT_SNAPSHOT_DIR_CLOSE:
        return afsplus_aros_snapshot_dir_close(context->filesystem, request->offset[0],
            owner);
    case AFSPLUS_EXT_SNAPSHOT_RESTORE_FILE:
        if (request->object[1] == 0) return ERROR_INVALID_LOCK;
        error = require_group(context, AFSPLUS_AROS_GROUP_SNAPSHOTS);
        if (error == 0) error = extension_lock(context, request->object[1], &second);
        if (error == 0) error = extension_name(request->name0, request->name_length[0]);
        if (error == 0) error = packet_now(context, &seconds, &nanoseconds);
        if (error != 0) return error;
        return afsplus_aros_snapshot_restore_file(context->filesystem,
            request->offset[0], request->object[0], second, request->name0,
            request->name_length[0], seconds, nanoseconds, owner,
            &request->output_value);
    case AFSPLUS_EXT_SNAPSHOT_RESTORE_TREE:
        if (request->object[1] == 0) return ERROR_INVALID_LOCK;
        if (request->length == 0 || request->length > UINT32_MAX
            || request->offset[1] == 0 || request->offset[1] > UINT32_MAX
            || request->buffer_size == 0 || request->buffer != NULL)
            return ERROR_BAD_NUMBER;
        error = require_group(context, AFSPLUS_AROS_GROUP_SNAPSHOTS);
        if (error == 0) error = extension_lock(context, request->object[1], &second);
        if (error == 0) error = extension_name(request->name0, request->name_length[0]);
        if (error == 0) error = packet_now(context, &seconds, &nanoseconds);
        if (error != 0) return error;
        return afsplus_aros_snapshot_restore_tree(context->filesystem,
            request->offset[0], request->object[0], second, request->name0,
            request->name_length[0], (uint32_t)request->length,
            (uint32_t)request->offset[1], request->buffer_size, seconds,
            nanoseconds, owner, &request->output_value);
    case AFSPLUS_EXT_RESTORE_RECLAIM:
        if (request->object[0] == 0) return ERROR_INVALID_LOCK;
        if (request->buffer == NULL || request->buffer_size < sizeof(struct AfsplusArosRestoreRecovery)
            || (uintptr_t)request->buffer % _Alignof(struct AfsplusArosRestoreRecovery) != 0)
            return ERROR_BAD_NUMBER;
        error = require_group(context, AFSPLUS_AROS_GROUP_RESTORE_RECOVERY);
        if (error == 0) error = extension_lock(context, request->object[0], &first);
        if (error == 0) error = packet_now(context, &seconds, &nanoseconds);
        if (error != 0) return error;
        return afsplus_aros_restore_reclaim(context->filesystem, first,
            (struct AfsplusArosRestoreRecovery *)request->buffer, seconds, nanoseconds);
    case AFSPLUS_EXT_COMMIT_POLICY:
        error = report_begin(request, sizeof(report.commit), &report);
        if (error == 0)
        {
            uint32_t size = report.commit.struct_size;

            report.commit = context->commit;
            report.commit.struct_size = size;
            report_end(request, &report);
        }
        return error;
    case AFSPLUS_EXT_TRACE_COUNTERS:
        error = require_group(context, AFSPLUS_AROS_GROUP_OBSERVE);
        if (error == 0)
            error = report_begin(request, sizeof(report.trace), &report);
        if (error == 0)
            error = afsplus_aros_trace_counters(context->filesystem,
                &report.trace);
        if (error == 0)
            report_end(request, &report);
        return error;
    case AFSPLUS_EXT_PACKET_COUNTS:
    {
        const struct AfsplusArosCountTable *table;
        uint32_t total;
        uint32_t room = request->buffer_size
            / (uint32_t)sizeof(struct AfsplusExtPacketCount);

        if (request->flags == AFSPLUS_EXT_COUNT_BY_ACTION)
            table = &context->by_action;
        else if (request->flags == AFSPLUS_EXT_COUNT_BY_ERROR)
            table = &context->by_error;
        else
            return ERROR_BAD_NUMBER;
        if (room != 0 && request->buffer == NULL)
            return ERROR_BAD_NUMBER;
        total = table->used + table->overflowed;
        if (room > total)
            room = total;
        /* The overflow slot directly follows the named ones only when the
         * table is full, which is the only time it exists. */
        if (room != 0)
            memcpy(request->buffer, table->slots,
                (size_t)room * sizeof(struct AfsplusExtPacketCount));
        request->output_count = room;
        request->output_value = total;
        return 0;
    }
    default:
        return ERROR_BAD_NUMBER;
    }
}

/* ACTION_AFSPLUS_EXT: see api/afsplus_ext_packet.h. The block lives in
 * application memory, which another task can change while the packet is
 * here. It is copied once; every check and every use reads the copy, and
 * only the three output fields are written back. */
static int32_t process_extension(struct AfsplusArosPacketContext *context,
    struct AfsplusExtRequest *shared, const struct DosPacket *packet)
{
    struct AfsplusExtRequest request;
    int32_t error;

    if (shared == NULL)
        return ERROR_REQUIRED_ARG_MISSING;
    /* The first eight bytes say how long the block is. Nothing beyond them
     * is read until they say the rest exists: a sender of another protocol,
     * or of a shorter future one, may own no more than that. */
    memcpy(&request, shared, AFSPLUS_EXT_PREFIX_BYTES);
    if (request.magic != AFSPLUS_EXT_MAGIC
        || request.version != AFSPLUS_EXT_VERSION
        || request.header_size < sizeof(request))
        return ERROR_BAD_NUMBER;
    memcpy((uint8_t *)&request + AFSPLUS_EXT_PREFIX_BYTES,
        (const uint8_t *)shared + AFSPLUS_EXT_PREFIX_BYTES,
        sizeof(request) - AFSPLUS_EXT_PREFIX_BYTES);
    /* A field that means nothing today must be zero, or it could never
     * mean anything tomorrow: a sender's stray bits would already be out
     * there. Only ADVISE and PACKET_COUNTS read flags. */
    if (request.reserved != 0
        || (request.flags != 0 && request.operation != AFSPLUS_EXT_ADVISE
            && request.operation != AFSPLUS_EXT_PACKET_COUNTS
            && request.operation != AFSPLUS_EXT_SET_ATTRIBUTE))
        return ERROR_BAD_NUMBER;
    request.output_count = 0;
    request.output_flags = 0;
    request.output_value = 0;
    if (request.operation >= AFSPLUS_EXT_SNAPSHOT_CREATE
        && request.operation <= AFSPLUS_EXT_SNAPSHOT_RESTORE_TREE
        && request.operation != AFSPLUS_EXT_SNAPSHOT_CLOSE
        && request.operation != AFSPLUS_EXT_SNAPSHOT_DIR_CLOSE)
    {
        error = context->authorize_backup == NULL ? ERROR_READ_PROTECTED
            : context->authorize_backup(context->callback_context, packet);
        if (error != 0) return error;
    }
    if (request.operation == AFSPLUS_EXT_SNAPSHOT_RESTORE_FILE
        || request.operation == AFSPLUS_EXT_SNAPSHOT_RESTORE_TREE
        || request.operation == AFSPLUS_EXT_RESTORE_RECLAIM)
    {
        error = context->authorize_restore == NULL ? ERROR_READ_PROTECTED
            : context->authorize_restore(context->callback_context, packet);
        if (error != 0) return error;
    }
    error = run_extension(context, &request, packet_owner(packet));
    /* ERROR_ACTION_NOT_KNOWN is what a handler without this packet answers,
     * and a client falls back on it. From here it would be a lie: the packet
     * is known, and what is missing is a group of the library, the volume's
     * capability or the handler's clock. */
    if (error == ERROR_ACTION_NOT_KNOWN)
        error = ERROR_NOT_IMPLEMENTED;
    shared->output_count = request.output_count;
    shared->output_flags = request.output_flags;
    shared->output_value = request.output_value;
    return error;
}

int32_t afsplus_aros_packet_process(
    struct AfsplusArosPacketContext *context, struct DosPacket *packet)
{
    SIPTR result = DOSFALSE;
    int64_t result64 = DOSFALSE;
    int32_t error = 0;
    uint32_t packet64 = 0;
    struct NotifyRequest *initial_notify = NULL;
    uint32_t deferred = 0;
    uint32_t released = 0;

    if (context == NULL || packet == NULL)
        return ERROR_BAD_NUMBER;
#if (__WORDSIZE != 64)
    if (is_packet64_action(packet->dp_Type))
    {
        struct DosPacket64 *wide = (struct DosPacket64 *)packet;
        packet64 = wide->dp_Res0 == DP64_INIT;
        if (!packet64)
        {
            store_packet_result(packet, DOSFALSE, DOSFALSE,
                ERROR_BAD_NUMBER, 0);
            return 0;
        }
    }
#endif

    if (context->media_removed)
    {
        switch (packet->dp_Type)
        {
        case ACTION_END:
        case ACTION_FREE_LOCK:
        case ACTION_FREE_RECORD:
        case ACTION_FREE_RECORD64:
        case ACTION_REMOVE_NOTIFY:
        case ACTION_DIE:
            break;
        default:
            store_packet_result(packet, DOSFALSE, DOSFALSE, ERROR_NO_DISK, packet64);
            count_packet(context, packet->dp_Type, ERROR_NO_DISK);
            return 0;
        }
    }
    else if (context->filesystem == NULL || context->inhibited)
    {
        switch (packet->dp_Type)
        {
        case ACTION_FORMAT:
        case ACTION_INHIBIT:
        case ACTION_INFO:
        case ACTION_INFO64:
        case ACTION_DISK_INFO:
        case ACTION_DISK_TYPE:
        case ACTION_CURRENT_VOLUME:
        case ACTION_IS_FILESYSTEM:
        case ACTION_FLUSH:
        case ACTION_DIE:
        case ACTION_REMOVE_NOTIFY:
            break;
        default:
            store_packet_result(packet, DOSFALSE, DOSFALSE,
                ERROR_NOT_A_DOS_DISK, packet64);
            count_packet(context, packet->dp_Type, ERROR_NOT_A_DOS_DISK);
            return 0;
        }
    }

    switch (packet->dp_Type)
    {
    case ACTION_LOCATE_OBJECT:
    {
        const uint8_t *path;
        uint32_t path_length = 0;
        uint64_t base;
        uint64_t id = 0;
        LONG native_access = (LONG)packet->dp_Arg3;
        uint32_t access = ffi_access(native_access, &error);
        struct AfsplusArosNativeLock *lock = NULL;

        if (error == 0)
            error = lock_id(context, (BPTR)packet->dp_Arg1, &base);
        if (error == 0)
            error = bstr_view(packet->dp_Arg2, &path, &path_length);
        if (error == 0)
            error = resolve_path_lock(context, base, path, path_length,
                access, &id);
        if (error == 0)
            lock = wrap_lock(context, id, native_access, &error);
        if (error != 0 && id != 0 && lock == NULL)
            (void)afsplus_aros_free_lock(context->filesystem, id);
        if (error == 0)
            result = (SIPTR)MKBADDR(lock);
        break;
    }
    case AFSPLUS_ACTION_EXAMINE_NAME64:
    {
        /* dos/dos64.h: find the object and describe it, in one packet. */
        struct AfsplusArosFileInfo info;
        uint8_t name[MAXFILENAMELENGTH];
        const uint8_t *path;
        uint32_t path_length = 0;
        uint64_t base;
        uint64_t id = 0;

        if ((BPTR)packet->dp_Arg3 == BNULL)
            error = ERROR_INVALID_LOCK;
        if (error == 0)
            error = lock_id(context, (BPTR)packet->dp_Arg1, &base);
        if (error == 0)
            error = bstr_view(packet->dp_Arg2, &path, &path_length);
        if (error == 0)
            error = resolve_path_lock(context, base, path, path_length,
                AFSPLUS_AROS_LOCK_SHARED, &id);
        if (error == 0)
            error = afsplus_aros_examine_lock(context->filesystem, id,
                &info, name, sizeof(name));
        if (error == 0)
            error = fill_fib(local_epoch(context), (struct FileInfoBlock *)BADDR(
                (BPTR)packet->dp_Arg3), 1, &info, name, NULL, 0);
        if (id != 0)
            (void)afsplus_aros_free_lock(context->filesystem, id);
        if (error == 0)
            result = DOSTRUE;
        break;
    }
    case ACTION_FREE_LOCK:
    {
        struct AfsplusArosNativeLock *lock = find_lock(context,
            (BPTR)packet->dp_Arg1);
        if (lock == NULL)
            error = ERROR_INVALID_LOCK;
        else
        {
            error = afsplus_aros_free_lock(context->filesystem, lock->id);
            if (error == 0)
            {
                unlink_lock(context, lock);
                result = DOSTRUE;
            }
        }
        break;
    }
    case ACTION_COPY_DIR:
    case ACTION_COPY_DIR_FH:
    {
        uint64_t id = 0;
        LONG native_access = SHARED_LOCK;
        struct AfsplusArosNativeLock *copy = NULL;

        if (packet->dp_Type == ACTION_COPY_DIR_FH)
        {
            struct AfsplusArosNativeFile *file = find_file(context,
                (BPTR)packet->dp_Arg1);
            if (file == NULL)
                error = ERROR_INVALID_LOCK;
            else
                error = afsplus_aros_lock_from_file(context->filesystem,
                    file->id, &id);
        }
        else if ((BPTR)packet->dp_Arg1 == BNULL)
            error = afsplus_aros_locate(context->filesystem, 0, NULL, 0,
                AFSPLUS_AROS_LOCK_SHARED, &id);
        else
        {
            struct AfsplusArosNativeLock *source = find_lock(context,
                (BPTR)packet->dp_Arg1);
            if (source == NULL)
                error = ERROR_INVALID_LOCK;
            else
            {
                native_access = source->public_lock.fl_Access;
                error = afsplus_aros_duplicate_lock(context->filesystem,
                    source->id, &id);
            }
        }
        if (error == 0)
            copy = wrap_lock(context, id, native_access, &error);
        if (error != 0 && id != 0 && copy == NULL)
            (void)afsplus_aros_free_lock(context->filesystem, id);
        if (error == 0)
            result = (SIPTR)MKBADDR(copy);
        break;
    }
    case ACTION_PARENT:
    case ACTION_PARENT_FH:
    {
        uint64_t id = 0;
        struct AfsplusArosNativeLock *parent = NULL;

        if (packet->dp_Type == ACTION_PARENT_FH)
        {
            struct AfsplusArosNativeFile *file = find_file(context,
                (BPTR)packet->dp_Arg1);
            if (file == NULL)
                error = ERROR_INVALID_LOCK;
            else
                error = afsplus_aros_parent_of_file(context->filesystem,
                    file->id, &id);
        }
        else
        {
            struct AfsplusArosNativeLock *lock = find_lock(context,
                (BPTR)packet->dp_Arg1);
            if (lock == NULL)
                error = ERROR_INVALID_LOCK;
            else
                error = afsplus_aros_parent_lock(context->filesystem,
                    lock->id, &id);
        }
        if (error == 0 && id != 0)
            parent = wrap_lock(context, id, SHARED_LOCK, &error);
        if (error != 0 && id != 0 && parent == NULL)
            (void)afsplus_aros_free_lock(context->filesystem, id);
        if (error == 0)
            result = parent != NULL ? (SIPTR)MKBADDR(parent) : 0;
        break;
    }
    case ACTION_SAME_LOCK:
    {
        uint64_t first;
        uint64_t second;
        uint32_t same = 0;

        error = lock_id(context, (BPTR)packet->dp_Arg1, &first);
        if (error == 0)
            error = lock_id(context, (BPTR)packet->dp_Arg2, &second);
        if (error == 0)
            error = afsplus_aros_same_lock(context->filesystem, first,
                second, &same);
        if (error == 0 && same)
            result = DOSTRUE;
        break;
    }
    case ACTION_FINDINPUT:
    case ACTION_FINDUPDATE:
    case ACTION_FINDOUTPUT:
    {
        AFSPLUS_PACKET_TRACE("find-output-enter");
        struct FileHandle *public_file = packet->dp_Arg1 != 0
            ? (struct FileHandle *)BADDR((BPTR)packet->dp_Arg1) : NULL;
        const uint8_t *path = NULL;
        uint32_t path_length = 0;
        uint64_t base;
        uint64_t id = 0;
        uint32_t mode;
        uint32_t writable;
        int64_t seconds = 0;
        uint32_t nanoseconds = 0;
        struct AfsplusResolvedParent parent;
        struct AfsplusArosNativeFile *file = NULL;
        uint32_t parent_ready = 0;

        if (public_file == NULL)
            error = ERROR_INVALID_LOCK;
        if (error == 0)
            error = lock_id(context, (BPTR)packet->dp_Arg2, &base);
        if (error == 0)
            error = bstr_view(packet->dp_Arg3, &path, &path_length);
        if (packet->dp_Type == ACTION_FINDINPUT)
        {
            /* MODE_OLDFILE: an existing file, which the handle may also
             * write, as the Fast File System and SFS let it. The library
             * answers the write on a volume that takes none. */
            mode = AFSPLUS_AROS_OPEN_OLD_FILE;
            writable = 1;
        }
        else if (packet->dp_Type == ACTION_FINDOUTPUT)
        {
            mode = AFSPLUS_AROS_OPEN_NEW_FILE;
            writable = 1;
        }
        else
        {
            mode = AFSPLUS_AROS_OPEN_READ_WRITE;
            writable = 1;
        }
        if (error == 0)
        {
            AFSPLUS_PACKET_TRACE("find-output-parent-before");
            error = resolve_parent(context, base, path, path_length, &parent);
            AFSPLUS_PACKET_TRACE("find-output-parent-after");
            parent_ready = error == 0;
        }
        if (error == 0 && writable)
        {
            AFSPLUS_PACKET_TRACE("find-output-now-before");
            error = packet_now(context, &seconds, &nanoseconds);
            AFSPLUS_PACKET_TRACE("find-output-now-after");
        }
        if (error == 0)
        {
            AFSPLUS_PACKET_TRACE("find-output-reserve-before");
            file = reserve_file(context, writable, &error);
            AFSPLUS_PACKET_TRACE("find-output-reserve-after");
        }
        if (error == 0)
        {
            AFSPLUS_PACKET_TRACE("find-output-rust-before");
            error = afsplus_aros_open(context->filesystem, parent.id,
                parent.leaf, parent.leaf_length, mode, seconds, nanoseconds,
                &id);
            AFSPLUS_PACKET_TRACE("find-output-rust-after");
        }
        if (error == 0)
        {
            AFSPLUS_PACKET_TRACE("find-output-publish");
            publish_file(context, file, id);
        }
        if (error != 0 && id != 0)
            (void)afsplus_aros_close(context->filesystem, id);
        if (error != 0 && file != NULL)
            discard_reserved_file(context, file);
        if (parent_ready)
            release_temporary_lock(context, parent.id, parent.owned);
        if (error == 0)
        {
            public_file->fh_Arg1 = (SIPTR)MKBADDR(file);
            public_file->fh_Port = DOSFALSE;
            result = DOSTRUE;
        }
        break;
    }
    case AFSPLUS_ACTION_READ_AT64:
    case AFSPLUS_ACTION_WRITE_AT64:
    {
        /* dos/dos64.h: transfer at *dp_Arg4, the handle's position is
           neither used nor changed. */
        struct AfsplusArosNativeFile *file = find_file(context,
            (BPTR)packet->dp_Arg1);
        const int64_t *at = (const int64_t *)packet->dp_Arg4;
        uint32_t count = 0;

        if (file == NULL)
            error = ERROR_INVALID_LOCK;
        if (error == 0 && (at == NULL || *at < 0 || packet->dp_Arg3 < 0
            || (uint64_t)packet->dp_Arg3 > UINT32_MAX
            || (packet->dp_Arg3 != 0 && packet->dp_Arg2 == 0)))
            error = ERROR_BAD_NUMBER;
        if (error == 0 && packet->dp_Type == AFSPLUS_ACTION_READ_AT64)
            error = afsplus_aros_read_at(context->filesystem, file->id,
                (uint64_t)*at, (uint8_t *)packet->dp_Arg2,
                (uint32_t)packet->dp_Arg3, &count);
        else if (error == 0)
        {
            int64_t seconds;
            uint32_t nanoseconds;
            if (!file->writable)
                error = ERROR_DISK_WRITE_PROTECTED;
            if (error == 0)
                error = packet_now(context, &seconds, &nanoseconds);
            if (error == 0)
                error = afsplus_aros_write_at(context->filesystem, file->id,
                    (uint64_t)*at, (const uint8_t *)packet->dp_Arg2,
                    (uint32_t)packet->dp_Arg3, seconds, nanoseconds, &count);
        }
        result = error == 0 ? (SIPTR)count : (SIPTR)-1;
        break;
    }
    case ACTION_READ:
    case ACTION_WRITE:
    {
        struct AfsplusArosNativeFile *file = find_file(context,
            (BPTR)packet->dp_Arg1);
        uint32_t count = 0;
        uint64_t requested;

        if (file == NULL)
            error = ERROR_INVALID_LOCK;
        requested = packet->dp_Arg3 < 0 ? UINT64_MAX
            : (uint64_t)packet->dp_Arg3;
        if (error == 0 && requested > UINT32_MAX)
            error = ERROR_BAD_NUMBER;
        if (error == 0 && requested != 0 && packet->dp_Arg2 == 0)
            error = ERROR_BAD_NUMBER;
        if (error == 0 && packet->dp_Type == ACTION_READ)
            error = afsplus_aros_read(context->filesystem, file->id,
                (uint8_t *)packet->dp_Arg2, (uint32_t)requested, &count);
        else if (error == 0)
        {
            int64_t seconds;
            uint32_t nanoseconds;
            if (!file->writable)
                error = ERROR_DISK_WRITE_PROTECTED;
            if (error == 0)
                error = packet_now(context, &seconds, &nanoseconds);
            if (error == 0)
                error = afsplus_aros_write(context->filesystem, file->id,
                    (const uint8_t *)packet->dp_Arg2, (uint32_t)requested,
                    seconds, nanoseconds, &count);
        }
        result = error == 0 ? (SIPTR)count : (SIPTR)-1;
        break;
    }
    case ACTION_SEEK:
    case ACTION_SEEK64:
    case ACTION_CHANGE_FILE_POSITION64:
    {
        struct AfsplusArosNativeFile *file = find_file(context,
            (BPTR)packet->dp_Arg1);
        int64_t offset;
        LONG native_mode;
        uint32_t mode;
        uint64_t old = 0;

        if (file == NULL)
            error = ERROR_INVALID_LOCK;
        if (packet->dp_Type == ACTION_SEEK64)
        {
            offset = 0;
            native_mode = (LONG)packet->dp_Arg3;
            if (error == 0 && (packet->dp_Arg2 == 0 || packet->dp_Arg4 == 0))
                error = ERROR_BAD_NUMBER;
            if (error == 0)
                memcpy(&offset, (const void *)packet->dp_Arg2, sizeof(offset));
        }
#if (__WORDSIZE != 64)
        else if (packet64)
        {
            struct DosPacket64 *wide = (struct DosPacket64 *)packet;
            offset = (int64_t)wide->dp_Arg2;
            native_mode = (LONG)wide->dp_Arg3;
        }
#endif
        else
        {
            offset = (int64_t)packet->dp_Arg2;
            native_mode = (LONG)packet->dp_Arg3;
        }
        mode = ffi_seek_mode(native_mode, &error);
        if (error == 0 && packet->dp_Type != ACTION_CHANGE_FILE_POSITION64)
        {
            error = afsplus_aros_file_position(context->filesystem,
                file->id, &old);
            if (error == 0 && packet->dp_Type == ACTION_SEEK
                && old > INT32_MAX)
                error = ERROR_OBJECT_TOO_LARGE;
            if (error == 0 && packet->dp_Type == ACTION_SEEK64
                && old > INT64_MAX)
                error = ERROR_OBJECT_TOO_LARGE;
        }
        if (error == 0)
            error = afsplus_aros_seek(context->filesystem, file->id, offset,
                mode, &old);
        if (error == 0)
        {
            result64 = packet->dp_Type == ACTION_CHANGE_FILE_POSITION64
                ? DOSTRUE : (int64_t)old;
            if (packet->dp_Type == ACTION_SEEK64)
            {
                memcpy((void *)packet->dp_Arg4, &result64, sizeof(result64));
                result = DOSTRUE;
            }
            else
                result = (SIPTR)result64;
        }
        else
        {
            result64 = -1;
            result = packet->dp_Type == ACTION_SEEK64 ? DOSFALSE : -1;
        }
        break;
    }
    case ACTION_SET_FILE_SIZE:
    case ACTION_SET_FILE_SIZE64:
    case ACTION_CHANGE_FILE_SIZE64:
    {
        struct AfsplusArosNativeFile *file = find_file(context,
            (BPTR)packet->dp_Arg1);
        int64_t offset;
        LONG native_mode;
        uint32_t mode;
        uint64_t size = 0;
        int64_t seconds;
        uint32_t nanoseconds;

        if (file == NULL)
            error = ERROR_INVALID_LOCK;
        else if (!file->writable)
            error = ERROR_DISK_WRITE_PROTECTED;
        if (packet->dp_Type == ACTION_SET_FILE_SIZE64)
        {
            offset = 0;
            native_mode = (LONG)packet->dp_Arg3;
            if (error == 0 && (packet->dp_Arg2 == 0 || packet->dp_Arg4 == 0))
                error = ERROR_BAD_NUMBER;
            if (error == 0)
                memcpy(&offset, (const void *)packet->dp_Arg2, sizeof(offset));
        }
#if (__WORDSIZE != 64)
        else if (packet64)
        {
            struct DosPacket64 *wide = (struct DosPacket64 *)packet;
            offset = (int64_t)wide->dp_Arg2;
            native_mode = (LONG)wide->dp_Arg3;
        }
#endif
        else
        {
            offset = (int64_t)packet->dp_Arg2;
            native_mode = (LONG)packet->dp_Arg3;
        }
        mode = ffi_seek_mode(native_mode, &error);
        if (error == 0 && packet->dp_Type == ACTION_SET_FILE_SIZE)
        {
            error = prospective_size(context, file->id, offset, mode, &size);
            if (error == 0 && size > INT32_MAX)
                error = ERROR_OBJECT_TOO_LARGE;
        }
        else if (error == 0 && packet->dp_Type == ACTION_SET_FILE_SIZE64)
        {
            error = prospective_size(context, file->id, offset, mode, &size);
            if (error == 0 && size > INT64_MAX)
                error = ERROR_OBJECT_TOO_LARGE;
        }
        if (error == 0)
            error = packet_now(context, &seconds, &nanoseconds);
        if (error == 0)
            error = afsplus_aros_set_file_size(context->filesystem, file->id,
                offset, mode, seconds, nanoseconds, &size);
        if (error == 0)
        {
            result64 = packet->dp_Type == ACTION_CHANGE_FILE_SIZE64
                ? DOSTRUE : (int64_t)size;
            if (packet->dp_Type == ACTION_SET_FILE_SIZE64)
            {
                memcpy((void *)packet->dp_Arg4, &result64, sizeof(result64));
                result = DOSTRUE;
            }
            else
                result = (SIPTR)result64;
        }
        else
        {
            result64 = -1;
            result = packet->dp_Type == ACTION_SET_FILE_SIZE64 ? DOSFALSE : -1;
        }
        break;
    }
    case ACTION_GET_FILE_POSITION64:
    case ACTION_GET_FILE_SIZE64:
    {
        struct AfsplusArosNativeFile *file = find_file(context,
            (BPTR)packet->dp_Arg1);
        uint64_t value = 0;

        if (file == NULL)
            error = ERROR_INVALID_LOCK;
        else if (packet->dp_Type == ACTION_GET_FILE_POSITION64)
            error = afsplus_aros_file_position(context->filesystem,
                file->id, &value);
        else
            error = afsplus_aros_file_size(context->filesystem, file->id,
                &value);
        if (error == 0 && value > INT64_MAX)
            error = ERROR_OBJECT_TOO_LARGE;
        result64 = error == 0 ? (int64_t)value : -1;
        result = error == 0 ? (SIPTR)result64 : (SIPTR)-1;
        break;
    }
    case ACTION_END:
    {
        struct AfsplusArosNativeFile *file = find_file(context,
            (BPTR)packet->dp_Arg1);

        if (file == NULL)
            error = ERROR_INVALID_LOCK;
        else
        {
            fail_parked_of(context, file, ERROR_INVALID_LOCK);
            released = 1;
            /* A close is not a durability point. ADR-121 lists the ones
             * that are, and Close() is not among them; AmigaDOS never
             * promised it and the Fast File System does not flush there
             * either. Synchronising here cost a whole checkpoint for every
             * written file, because a write to a file the open window
             * created makes that window unloggable. A program that needs
             * its bytes on the medium asks for them with Flush() or an
             * fsync of the handle. */
            error = afsplus_aros_close(context->filesystem, file->id);
            unlink_file(context, file);
            if (error == 0)
                result = DOSTRUE;
        }
        break;
    }
    case ACTION_CREATE_DIR:
    {
        const uint8_t *path;
        uint32_t path_length = 0;
        uint64_t base;
        uint64_t id = 0;
        int64_t seconds;
        uint32_t nanoseconds;
        struct AfsplusResolvedParent parent;
        struct AfsplusArosNativeLock *lock = NULL;
        uint32_t parent_ready = 0;

        error = lock_id(context, (BPTR)packet->dp_Arg1, &base);
        if (error == 0)
            error = bstr_view(packet->dp_Arg2, &path, &path_length);
        if (error == 0)
        {
            error = resolve_parent(context, base, path, path_length, &parent);
            parent_ready = error == 0;
        }
        if (error == 0)
            error = packet_now(context, &seconds, &nanoseconds);
        if (error == 0)
            lock = reserve_lock(context, SHARED_LOCK, &error);
        if (error == 0)
            error = afsplus_aros_create_directory(context->filesystem,
                parent.id, parent.leaf, parent.leaf_length, seconds,
                nanoseconds, &id);
        if (error == 0)
            publish_lock(context, lock, id);
        if (error != 0 && id != 0)
            (void)afsplus_aros_free_lock(context->filesystem, id);
        if (error != 0 && lock != NULL)
            discard_reserved_lock(context, lock);
        if (parent_ready)
            release_temporary_lock(context, parent.id, parent.owned);
        if (error == 0)
            result = (SIPTR)MKBADDR(lock);
        break;
    }
    case ACTION_DELETE_OBJECT:
    {
        const uint8_t *path;
        uint32_t path_length = 0;
        uint64_t base;
        int64_t seconds;
        uint32_t nanoseconds;
        struct AfsplusResolvedParent parent;
        uint32_t parent_ready = 0;

        error = lock_id(context, (BPTR)packet->dp_Arg1, &base);
        if (error == 0)
            error = bstr_view(packet->dp_Arg2, &path, &path_length);
        if (error == 0)
        {
            error = resolve_parent(context, base, path, path_length, &parent);
            parent_ready = error == 0;
        }
        if (error == 0)
            error = packet_now(context, &seconds, &nanoseconds);
        if (error == 0)
            error = afsplus_aros_delete_object(context->filesystem,
                parent.id, parent.leaf, parent.leaf_length, seconds,
                nanoseconds);
        if (parent_ready)
            release_temporary_lock(context, parent.id, parent.owned);
        if (error == 0)
            result = DOSTRUE;
        break;
    }
    case ACTION_RENAME_OBJECT:
    case AFSPLUS_ACTION_REPLACE_OBJECT:
    {
        const uint8_t *source_path;
        const uint8_t *target_path;
        uint32_t source_length;
        uint32_t target_length;
        uint64_t source_base;
        uint64_t target_base;
        int64_t seconds;
        uint32_t nanoseconds;
        struct AfsplusResolvedParent source;
        struct AfsplusResolvedParent target;
        uint32_t source_ready = 0;
        uint32_t target_ready = 0;

        /* ACTION_REPLACE_OBJECT is a standard DOS action. Without the group
         * the handler does not know it, and says so before it reads an
         * argument: a caller takes ERROR_ACTION_NOT_KNOWN, and no other
         * value, as "use another route". */
        if (packet->dp_Type == AFSPLUS_ACTION_REPLACE_OBJECT)
            error = require_group(context, AFSPLUS_AROS_GROUP_API_V2);
        if (error == 0)
            error = lock_id(context, (BPTR)packet->dp_Arg1, &source_base);
        if (error == 0)
            error = lock_id(context, (BPTR)packet->dp_Arg3, &target_base);
        if (error == 0)
            error = bstr_view(packet->dp_Arg2, &source_path, &source_length);
        if (error == 0)
            error = bstr_view(packet->dp_Arg4, &target_path, &target_length);
        if (error == 0)
        {
            error = resolve_parent(context, source_base, source_path,
                source_length, &source);
            source_ready = error == 0;
        }
        if (error == 0)
        {
            error = resolve_parent(context, target_base, target_path,
                target_length, &target);
            target_ready = error == 0;
        }
        if (error == 0)
            error = packet_now(context, &seconds, &nanoseconds);
        if (error == 0 && packet->dp_Type == AFSPLUS_ACTION_REPLACE_OBJECT)
            error = afsplus_aros_replace(context->filesystem, source.id,
                source.leaf, source.leaf_length, target.id, target.leaf,
                target.leaf_length, seconds, nanoseconds);
        else if (error == 0)
            error = afsplus_aros_rename(context->filesystem, source.id,
                source.leaf, source.leaf_length, target.id, target.leaf,
                target.leaf_length, seconds, nanoseconds);
        if (target_ready)
            release_temporary_lock(context, target.id, target.owned);
        if (source_ready)
            release_temporary_lock(context, source.id, source.owned);
        if (error == 0)
            result = DOSTRUE;
        break;
    }
    case ACTION_MAKE_LINK:
    {
        const uint8_t *path;
        uint32_t path_length = 0;
        uint64_t base;
        int64_t seconds;
        uint32_t nanoseconds;
        struct AfsplusResolvedParent parent;
        struct AfsplusArosNativeLock *source;
        uint32_t parent_ready = 0;

        uint32_t soft = (LONG)packet->dp_Arg4 == LINK_SOFT;

        error = lock_id(context, (BPTR)packet->dp_Arg1, &base);
        source = soft ? NULL : find_lock(context, (BPTR)packet->dp_Arg3);
        if (error == 0 && !soft && (LONG)packet->dp_Arg4 != LINK_HARD)
            error = ERROR_ACTION_NOT_KNOWN;
        if (error == 0 && !soft && source == NULL)
            error = ERROR_INVALID_LOCK;
        if (error == 0 && soft)
            error = require_group(context, AFSPLUS_AROS_GROUP_SOFT_LINKS);
        if (error == 0 && soft && packet->dp_Arg3 == 0)
            error = ERROR_REQUIRED_ARG_MISSING;
        if (error == 0)
            error = bstr_view(packet->dp_Arg2, &path, &path_length);
        if (error == 0)
        {
            error = resolve_parent(context, base, path, path_length, &parent);
            parent_ready = error == 0;
        }
        if (error == 0)
            error = packet_now(context, &seconds, &nanoseconds);
        if (error == 0 && soft)
        {
            const uint8_t *target = (const uint8_t *)packet->dp_Arg3;

            error = afsplus_aros_make_soft_link(context->filesystem,
                parent.id, parent.leaf, parent.leaf_length, target,
                c_string_length(target), seconds, nanoseconds);
        }
        else if (error == 0)
            error = afsplus_aros_make_hard_link(context->filesystem,
                parent.id, parent.leaf, parent.leaf_length, source->id,
                seconds, nanoseconds);
        if (parent_ready)
            release_temporary_lock(context, parent.id, parent.owned);
        if (error == 0)
            result = DOSTRUE;
        break;
    }
    case ACTION_SET_COMMENT:
    {
        const uint8_t *path;
        const uint8_t *comment;
        uint32_t path_length = 0;
        uint32_t comment_length = 0;
        uint64_t base;
        int64_t seconds;
        uint32_t nanoseconds;
        struct AfsplusResolvedParent object;
        uint32_t object_ready = 0;

        error = require_group(context, AFSPLUS_AROS_GROUP_DOS_COMMENT);
        if (error == 0)
            error = lock_id(context, (BPTR)packet->dp_Arg2, &base);
        if (error == 0)
            error = bstr_view(packet->dp_Arg3, &path, &path_length);
        if (error == 0)
            error = bstr_view(packet->dp_Arg4, &comment, &comment_length);
        if (error == 0 && comment_length > AFSPLUS_DOS_COMMENT_MAX)
            error = ERROR_COMMENT_TOO_BIG;
        if (error == 0)
        {
            error = resolve_named_object(context, base, path, path_length,
                &object);
            object_ready = error == 0;
        }
        if (error == 0)
            error = packet_now(context, &seconds, &nanoseconds);
        if (error == 0)
            error = afsplus_aros_set_comment(context->filesystem, object.id,
                object.leaf, object.leaf_length, comment, comment_length,
                seconds, nanoseconds);
        if (object_ready)
            release_temporary_lock(context, object.id, object.owned);
        if (error == 0)
            result = DOSTRUE;
        break;
    }
    case ACTION_SET_PROTECT:
    case ACTION_SET_OWNER:
    case ACTION_SET_DATE:
    {
        const uint8_t *path;
        uint32_t path_length = 0;
        uint64_t base;
        int64_t seconds;
        uint32_t nanoseconds;
        int64_t modified_seconds = 0;
        uint32_t modified_nanoseconds = 0;
        struct AfsplusResolvedParent object;
        uint32_t object_ready = 0;

        error = require_group(context, AFSPLUS_AROS_GROUP_DOS_METADATA);
        if (error == 0)
            error = lock_id(context, (BPTR)packet->dp_Arg2, &base);
        if (error == 0)
            error = bstr_view(packet->dp_Arg3, &path, &path_length);
        if (error == 0 && packet->dp_Type == ACTION_SET_DATE)
            error = datestamp_to_unix(local_epoch(context),
                (const struct DateStamp *)packet->dp_Arg4,
                &modified_seconds, &modified_nanoseconds);
        if (error == 0)
        {
            error = resolve_named_object(context, base, path, path_length,
                &object);
            object_ready = error == 0;
        }
        if (error == 0)
            error = packet_now(context, &seconds, &nanoseconds);
        if (error == 0 && packet->dp_Type == ACTION_SET_PROTECT)
            error = afsplus_aros_set_protection(context->filesystem,
                object.id, object.leaf, object.leaf_length,
                (uint32_t)packet->dp_Arg4, seconds, nanoseconds);
        else if (error == 0 && packet->dp_Type == ACTION_SET_OWNER)
            error = afsplus_aros_set_owner(context->filesystem,
                object.id, object.leaf, object.leaf_length,
                ((uint32_t)packet->dp_Arg4 >> 16) & UINT16_MAX,
                (uint32_t)packet->dp_Arg4 & UINT16_MAX, seconds, nanoseconds);
        else if (error == 0)
            error = afsplus_aros_set_modified(context->filesystem,
                object.id, object.leaf, object.leaf_length, modified_seconds,
                modified_nanoseconds, seconds, nanoseconds);
        if (object_ready)
            release_temporary_lock(context, object.id, object.owned);
        if (error == 0)
            result = DOSTRUE;
        break;
    }
    case ACTION_READ_LINK:
    {
        const uint8_t *path = (const uint8_t *)packet->dp_Arg2;
        uint8_t *buffer = (uint8_t *)packet->dp_Arg3;
        uint64_t base;

        result = -1;
        error = require_group(context, AFSPLUS_AROS_GROUP_SOFT_LINKS);
        if (error == 0)
            error = lock_id(context, (BPTR)packet->dp_Arg1, &base);
        if (error == 0 && (path == NULL || buffer == NULL
            || packet->dp_Arg4 <= 0))
            error = ERROR_REQUIRED_ARG_MISSING;
        if (error == 0)
        {
            uint32_t capacity = packet->dp_Arg4 > (SIPTR)UINT32_MAX
                ? UINT32_MAX : (uint32_t)packet->dp_Arg4;

            result = read_link_path(context, base, path,
                c_string_length(path), buffer, capacity, &error);
            if (result == -2)
                error = ERROR_LINE_TOO_LONG;
        }
        break;
    }
    case ACTION_EXAMINE_OBJECT:
    case ACTION_EXAMINE_OBJECT64:
    case ACTION_EXAMINE_FH:
    case ACTION_EXAMINE_FH64:
    case ACTION_EXAMINE_NEXT:
    case ACTION_EXAMINE_NEXT64:
    {
        struct AfsplusArosFileInfo info;
        uint8_t name[MAXFILENAMELENGTH];
        uint8_t comment[AFSPLUS_DOS_COMMENT_MAX];
        uint32_t comment_length = 0;
        uint64_t temporary_root = 0;
        uint64_t id = 0;
        /* A library without the comment group reports no comment. */
        uint32_t comments = require_group(context,
            AFSPLUS_AROS_GROUP_DOS_COMMENT) == 0;

        if ((BPTR)packet->dp_Arg2 == BNULL)
            error = ERROR_INVALID_LOCK;
        if (packet->dp_Type == ACTION_EXAMINE_FH
            || packet->dp_Type == ACTION_EXAMINE_FH64)
        {
            struct AfsplusArosNativeFile *file = find_file(context,
                (BPTR)packet->dp_Arg1);
            if (error == 0 && file == NULL)
                error = ERROR_INVALID_LOCK;
            else if (error == 0)
                error = afsplus_aros_examine_file(context->filesystem,
                    file->id, &info, name, sizeof(name));
            if (error == 0 && comments)
                error = afsplus_aros_file_comment(context->filesystem,
                    file->id, comment, sizeof(comment), &comment_length);
        }
        else
        {
            struct AfsplusArosNativeLock *lock = find_lock(context,
                (BPTR)packet->dp_Arg1);
            if (error == 0 && (BPTR)packet->dp_Arg1 == BNULL
                && (packet->dp_Type == ACTION_EXAMINE_OBJECT
                    || packet->dp_Type == ACTION_EXAMINE_OBJECT64))
            {
                error = afsplus_aros_locate(context->filesystem, 0, NULL, 0,
                    AFSPLUS_AROS_LOCK_SHARED, &temporary_root);
                id = temporary_root;
            }
            else if (error == 0 && lock == NULL)
                error = ERROR_INVALID_LOCK;
            else if (error == 0)
                id = lock->id;
            if (error == 0 && lock != NULL
                && packet->dp_Type != ACTION_EXAMINE_FH
                && packet->dp_Type != ACTION_EXAMINE_FH64)
            {
                /* Examine and ExNext move the lock's only directory cursor,
                 * so an ExAll sequence on the same lock ends here and its
                 * continuation is refused instead of skipping entries. */
                lock->exall_pending = 0;
                lock->exall_key = 0;
            }

            if (error == 0 && (packet->dp_Type == ACTION_EXAMINE_OBJECT
                    || packet->dp_Type == ACTION_EXAMINE_OBJECT64))
                error = afsplus_aros_rewind_directory(context->filesystem,
                    id);
            if (error == 0 && (packet->dp_Type == ACTION_EXAMINE_NEXT
                    || packet->dp_Type == ACTION_EXAMINE_NEXT64))
            {
                /* One byte of fib_FileName holds the BCPL length. */
                error = afsplus_aros_examine_next(context->filesystem, id,
                    &info, name, sizeof(name) - 1);
                /* The entry is a child of the examined directory. */
                if (error == 0 && comments)
                    error = afsplus_aros_comment(context->filesystem, id,
                        name, info.name_length, comment, sizeof(comment),
                        &comment_length);
            }
            else if (error == 0)
            {
                error = afsplus_aros_examine_lock(context->filesystem, id,
                    &info, name, sizeof(name));
                if (error == 0 && comments)
                    error = afsplus_aros_comment(context->filesystem, id,
                        NULL, 0, comment, sizeof(comment), &comment_length);
            }
        }
        if (error == 0)
            error = fill_packet_fib(local_epoch(context), packet->dp_Type,
                (BPTR)packet->dp_Arg2, &info, name, comment,
                comment_length);
        if (temporary_root != 0)
            (void)afsplus_aros_free_lock(context->filesystem,
                temporary_root);
        if (error == 0)
            result = DOSTRUE;
        break;
    }
    case ACTION_EXAMINE_ALL:
    {
        int64_t epoch = local_epoch(context);
        struct AfsplusArosNativeLock *lock = find_lock(context,
            (BPTR)packet->dp_Arg1);
        uint8_t *cursor = (uint8_t *)packet->dp_Arg2;
        LONG type = (LONG)packet->dp_Arg4;
        struct ExAllControl *control = (struct ExAllControl *)packet->dp_Arg5;
        struct ExAllData *last = NULL;
        uint8_t *end;
        uint32_t finished = 0;

        /* Every return, errors included, reports its own entry count. */
        if (control != NULL)
            control->eac_Entries = 0;
        if (lock == NULL)
            error = ERROR_INVALID_LOCK;
        else if (cursor == NULL || control == NULL || packet->dp_Arg3 <= 0)
            error = ERROR_REQUIRED_ARG_MISSING;
        else if (type < ED_NAME || type > ED_SIZE64)
            error = ERROR_BAD_NUMBER;
        /* Pattern and hook matching need dos.library, which this layer never
         * calls; dos.library then emulates ExAll through ExNext. */
        else if (control->eac_MatchString != NULL
            || control->eac_MatchFunc != NULL)
            error = ERROR_ACTION_NOT_KNOWN;
        if (error == 0 && lock->exall == NULL)
        {
            lock->exall = context->allocate(context->callback_context,
                sizeof(*lock->exall));
            if (lock->exall == NULL)
                error = ERROR_NO_FREE_STORE;
            lock->exall_pending = 0;
        }
        /* A lock has one directory cursor. A zero key starts a sequence,
         * which takes the cursor over; a continuation whose key no longer
         * owns the cursor is refused, never served from the wrong place. */
        if (error == 0 && control->eac_LastKey == 0)
        {
            lock->exall_pending = 0;
            error = afsplus_aros_rewind_directory(context->filesystem,
                lock->id);
            if (error == 0)
            {
                if (++context->exall_serial == 0)
                    context->exall_serial = 1;
                lock->exall_key = context->exall_serial;
                control->eac_LastKey = lock->exall_key;
            }
        }
        else if (error == 0 && (lock->exall_key == 0
            || control->eac_LastKey != (IPTR)lock->exall_key))
            error = ERROR_OBJECT_IN_USE;
        if (error != 0)
            break;

        end = cursor + (size_t)packet->dp_Arg3;
        while (control->eac_Entries < AFSPLUS_EXALL_BATCH)
        {
            if (!lock->exall_pending)
            {
                memset(lock->exall, 0, sizeof(*lock->exall));
                error = afsplus_aros_examine_next(context->filesystem,
                    lock->id, &lock->exall->info, lock->exall->name,
                    sizeof(lock->exall->name));
                if (error == ERROR_NO_MORE_ENTRIES)
                    finished = 1;
                if (error == 0 && type >= ED_COMMENT
                    && require_group(context,
                        AFSPLUS_AROS_GROUP_DOS_COMMENT) == 0)
                    error = afsplus_aros_comment(context->filesystem,
                        lock->id, lock->exall->name,
                        lock->exall->info.name_length, lock->exall->comment,
                        sizeof(lock->exall->comment),
                        &lock->exall->comment_length);
                if (error != 0)
                    break;
                lock->exall_pending = 1;
            }
            if (!exall_append(epoch, &cursor, end, type, lock->exall, &last))
            {
                /* Kept for the next call. A buffer too small for one entry
                 * is the caller's error. */
                if (control->eac_Entries == 0)
                    error = ERROR_BUFFER_OVERFLOW;
                break;
            }
            lock->exall_pending = 0;
            control->eac_Entries++;
        }
        if (finished)
        {
            error = ERROR_NO_MORE_ENTRIES;
            lock->exall_key = 0;
        }
        /* A read that fails after entries were packed must not discard
         * them: they are returned, and the next call meets the failure with
         * an empty buffer. */
        else if (error != 0 && error != ERROR_BUFFER_OVERFLOW
            && control->eac_Entries != 0)
            error = 0;
        if (error == 0)
            result = DOSTRUE;
        break;
    }
    case ACTION_EXAMINE_ALL_END:
    {
        struct AfsplusArosNativeLock *lock = find_lock(context,
            (BPTR)packet->dp_Arg1);

        if (lock == NULL)
            error = ERROR_INVALID_LOCK;
        else
        {
            lock->exall_pending = 0;
            lock->exall_key = 0;
            error = afsplus_aros_rewind_directory(context->filesystem,
                lock->id);
        }
        if (error == 0)
            result = DOSTRUE;
        break;
    }
    case ACTION_INFO:
    case ACTION_INFO64:
    case ACTION_DISK_INFO:
    {
        struct AfsplusArosDiskInfo info;
        BPTR destination = (BPTR)(packet->dp_Type == ACTION_DISK_INFO
            ? packet->dp_Arg1 : packet->dp_Arg2);

        /* 2020 is also used by proposed console geometry packets. They
         * carry fh_Arg1 and a raw small buffer, not a volume lock and BPTR.
         * Refuse file tokens before interpreting or touching that buffer. */
        if (packet->dp_Type != ACTION_DISK_INFO)
        {
            uint64_t ignored;
            if (packet->dp_Type == ACTION_INFO64
                && find_file(context, (BPTR)packet->dp_Arg1) != NULL)
                error = ERROR_ACTION_NOT_KNOWN;
            else
                error = lock_id(context, (BPTR)packet->dp_Arg1, &ignored);
        }
        if (error == 0 && context->filesystem == NULL)
        {
            memset(&info, 0, sizeof(info));
            info.disk_type = ID_NOT_REALLY_DOS;
            info.bytes_per_block = 4096;
        }
        else if (error == 0)
            error = afsplus_aros_disk_info(context->filesystem, &info);
        if (error == 0)
            error = fill_packet_info(context, packet->dp_Type, destination,
                &info);
        if (error == 0)
            result = DOSTRUE;
        break;
    }
    case ACTION_FLUSH:
        if (context->filesystem != NULL)
            error = afsplus_aros_flush(context->filesystem);
        if (error == 0)
            result = DOSTRUE;
        break;
    case ACTION_FORMAT:
    {
        const uint8_t *name = NULL;
        uint32_t length = 0;
        uint32_t dos_type = (uint32_t)packet->dp_Arg2;

        if (context->format == NULL)
            error = ERROR_ACTION_NOT_KNOWN;
        else if (dos_type != UINT32_C(0x4146532b))
            error = ERROR_BAD_NUMBER;
        else if (context->locks != NULL || context->files != NULL
            || context->notifies != NULL || context->parked_count != 0)
            error = ERROR_OBJECT_IN_USE;
        if (error == 0 && context->filesystem != NULL)
        {
            struct AfsplusArosDiskInfo info;

            error = afsplus_aros_disk_info(context->filesystem, &info);
            if (error == 0 && info.write_protected)
                error = ERROR_DISK_WRITE_PROTECTED;
            if (error == 0 && info.in_use)
                error = ERROR_OBJECT_IN_USE;
        }
        if (error == 0)
            error = bstr_view(packet->dp_Arg1, &name, &length);
        if (error == 0 && length == 0)
            error = ERROR_INVALID_COMPONENT_NAME;
        if (error == 0)
            error = context->format(context->callback_context, name, length,
                dos_type, &context->filesystem, &context->volume_node);
        if (error == 0 && context->filesystem == NULL)
            error = ERROR_NOT_A_DOS_DISK;
        if (error == 0)
            result = DOSTRUE;
        break;
    }
    case ACTION_INHIBIT:
        if (packet->dp_Arg1 == DOSTRUE)
        {
            if (context->locks != NULL || context->files != NULL)
                error = ERROR_OBJECT_IN_USE;
            else if (!context->inhibited)
            {
                if (context->filesystem != NULL)
                    error = afsplus_aros_flush(context->filesystem);
                if (error == 0)
                    context->inhibited = 1;
            }
        }
        else
            context->inhibited = 0;
        if (error == 0)
            result = DOSTRUE;
        break;
    case ACTION_CURRENT_VOLUME:
        result = (SIPTR)context->volume_node;
        break;
    case ACTION_DISK_TYPE:
    {
        struct AfsplusArosDiskInfo info;
        if (context->filesystem == NULL)
            info.disk_type = ID_NOT_REALLY_DOS;
        else
            error = afsplus_aros_disk_info(context->filesystem, &info);
        if (error == 0)
            result = (SIPTR)info.disk_type;
        break;
    }
    case ACTION_IS_FILESYSTEM:
        result = DOSTRUE;
        break;
    case ACTION_MORE_CACHE:
    {
        /* dp_Arg1 buffers more, or fewer when negative; dp_Res1 the read
         * cache now asked for, in blocks. */
        struct AfsplusArosCounters counters;
        uint32_t granted = 0;

        error = require_group(context, AFSPLUS_AROS_GROUP_CACHE);
        if (error == 0)
        {
            memset(&counters, 0, sizeof(counters));
            counters.struct_size = sizeof(counters);
            error = afsplus_aros_counters(context->filesystem, &counters);
        }
        if (error == 0)
        {
            int64_t wanted = (int64_t)counters.cache_blocks
                + (int64_t)(LONG)packet->dp_Arg1;

            if (wanted < 0)
                wanted = 0;
            if (wanted > (int64_t)UINT32_MAX)
                wanted = (int64_t)UINT32_MAX;
            error = afsplus_aros_set_cache_blocks(context->filesystem,
                (uint32_t)wanted, &granted);
        }
        if (error == 0)
            result = (SIPTR)granted;
        break;
    }
    case ACTION_DIE:
        /* A registered NotifyRequest points at the handler port through
         * nr_Handler; EndNotify sends ACTION_REMOVE_NOTIFY there. The port
         * must outlive every registration. */
        if (context->locks != NULL || context->files != NULL
            || has_notify_request(context))
            error = ERROR_OBJECT_IN_USE;
        else
        {
            if (context->filesystem != NULL)
            {
                struct AfsplusArosDiskInfo info;
                error = afsplus_aros_disk_info(context->filesystem, &info);
                if (error == 0 && info.in_use) error = ERROR_OBJECT_IN_USE;
                if (error == 0 && !context->media_removed)
                    error = afsplus_aros_flush(context->filesystem);
            }
            if (error == 0)
            {
                context->quit = 1;
                result = DOSTRUE;
            }
        }
        break;
    case ACTION_LOCK_RECORD64:
    case ACTION_FREE_RECORD64:
    case ACTION_LOCK_RECORD:
    case ACTION_FREE_RECORD:
    {
        struct AfsplusArosNativeFile *file = find_file(context,
            (BPTR)packet->dp_Arg1);
        uint32_t wide = packet->dp_Type != ACTION_LOCK_RECORD
            && packet->dp_Type != ACTION_FREE_RECORD;
        uint32_t freeing = packet->dp_Type == ACTION_FREE_RECORD
            || packet->dp_Type == ACTION_FREE_RECORD64;
        /* Classic arguments are unsigned 32-bit values in a signed slot. */
        uint64_t offset = (uint64_t)(ULONG)packet->dp_Arg2;
        uint64_t length = (uint64_t)(ULONG)packet->dp_Arg3;
        LONG mode = (LONG)packet->dp_Arg4;

        error = require_group(context, AFSPLUS_AROS_GROUP_DOS_RECORDS);
        if (error == 0 && file == NULL)
            error = ERROR_INVALID_LOCK;
        if (error == 0 && wide)
        {
            if (packet->dp_Arg2 == 0 || packet->dp_Arg3 == 0)
                error = ERROR_BAD_NUMBER;
            else
            {
                memcpy(&offset, (const void *)packet->dp_Arg2, sizeof(offset));
                memcpy(&length, (const void *)packet->dp_Arg3, sizeof(length));
            }
        }
        if (error == 0 && freeing)
        {
            error = afsplus_aros_free_record(context->filesystem, file->id,
                offset, length);
            released = error == 0;
        }
        else if (error == 0 && (mode < REC_EXCLUSIVE
            || mode > REC_SHARED_IMMED))
            error = ERROR_BAD_NUMBER;
        else if (error == 0)
        {
            error = afsplus_aros_lock_record(context->filesystem, file->id,
                offset, length,
                mode == REC_EXCLUSIVE || mode == REC_EXCLUSIVE_IMMED);
            /* A waiting mode whose range is taken waits dp_Arg5 ticks when
             * the handler can take the packet back later and the table has
             * room; otherwise its wait is reported as expired at once. */
            if (error == ERROR_LOCK_COLLISION
                && (mode == REC_EXCLUSIVE || mode == REC_SHARED))
            {
                if (context->complete != NULL && packet->dp_Arg5 > 0
                    && context->parked_count < AFSPLUS_AROS_PARKED_MAX)
                {
                    struct AfsplusArosParked *entry =
                        &context->parked[context->parked_count++];

                    entry->packet = packet;
                    entry->file = file;
                    entry->offset = offset;
                    entry->length = length;
                    entry->exclusive = mode == REC_EXCLUSIVE;
                    entry->remaining_ticks =
                        (uint64_t)packet->dp_Arg5 > UINT32_MAX
                        ? UINT32_MAX : (uint32_t)packet->dp_Arg5;
                    entry->packet64 = packet64;
                    deferred = 1;
                    error = 0;
                }
                else
                    error = ERROR_LOCK_TIMEOUT;
            }
        }
        if (error == 0)
            result = DOSTRUE;
        break;
    }
    case ACTION_AFSPLUS_EXT:
        error = process_extension(context,
            (struct AfsplusExtRequest *)packet->dp_Arg1, packet);
        if (error == 0)
            result = DOSTRUE;
        break;
    case ACTION_RENAME_DISK:
    {
        const uint8_t *name;
        uint32_t name_length = 0;
        int64_t seconds;
        uint32_t nanoseconds;

        if (context->relabel == NULL)
            error = ERROR_ACTION_NOT_KNOWN;
        if (error == 0)
            error = require_group(context, AFSPLUS_AROS_GROUP_VOLUME_LABEL);
        if (error == 0)
            error = bstr_view(packet->dp_Arg1, &name, &name_length);
        if (error == 0)
            error = packet_now(context, &seconds, &nanoseconds);
        /* Neither side changes alone: the handler first secures what it
         * needs to rename the DOS node, then the volume takes the label, then
         * the node follows or the preparation is undone. */
        if (error == 0)
            error = context->relabel(context->callback_context,
                AFSPLUS_AROS_RELABEL_PREPARE, name, name_length);
        if (error == 0)
        {
            error = afsplus_aros_set_volume_label(context->filesystem, name,
                name_length, seconds, nanoseconds);
            (void)context->relabel(context->callback_context,
                error == 0 ? AFSPLUS_AROS_RELABEL_COMMIT
                    : AFSPLUS_AROS_RELABEL_ABORT, name, name_length);
        }
        if (error == 0)
            result = DOSTRUE;
        break;
    }
    case ACTION_WRITE_PROTECT:
        /* Added to the DOS_HANDLES group by interface revision 9. */
        error = require_group(context, AFSPLUS_AROS_GROUP_DOS_HANDLES);
        if (error == 0 && context->revision < 9)
            error = ERROR_ACTION_NOT_KNOWN;
        if (error == 0)
            error = afsplus_aros_set_write_protect(context->filesystem,
                packet->dp_Arg1 != DOSFALSE, (uint32_t)packet->dp_Arg2);
        if (error == 0)
            result = DOSTRUE;
        break;
    case ACTION_FH_FROM_LOCK:
    {
        struct FileHandle *public_file = packet->dp_Arg1 != 0
            ? (struct FileHandle *)BADDR((BPTR)packet->dp_Arg1) : NULL;
        struct AfsplusArosNativeLock *lock = find_lock(context,
            (BPTR)packet->dp_Arg2);
        struct AfsplusArosNativeFile *file = NULL;
        struct AfsplusArosDiskInfo disk;
        uint64_t id = 0;

        error = require_group(context, AFSPLUS_AROS_GROUP_DOS_HANDLES);
        if (error == 0 && (public_file == NULL || lock == NULL))
            error = ERROR_INVALID_LOCK;
        if (error == 0)
            error = afsplus_aros_disk_info(context->filesystem, &disk);
        if (error == 0)
            file = reserve_file(context, !disk.write_protected, &error);
        if (error == 0)
            error = afsplus_aros_open_from_lock(context->filesystem,
                lock->id, &id);
        if (error != 0)
        {
            /* The lock is untouched and stays the caller's. */
            if (file != NULL)
                discard_reserved_file(context, file);
            break;
        }
        /* The filesystem consumed the lock: only its wrapper is left. */
        unlink_lock(context, lock);
        publish_file(context, file, id);
        public_file->fh_Arg1 = (SIPTR)MKBADDR(file);
        public_file->fh_Port = DOSFALSE;
        result = DOSTRUE;
        break;
    }
    case ACTION_CHANGE_MODE:
    {
        uint32_t access = 0;

        error = require_group(context, AFSPLUS_AROS_GROUP_DOS_HANDLES);
        if (error == 0)
            switch ((LONG)packet->dp_Arg3)
            {
            case SHARED_LOCK:
            case MODE_OLDFILE:
            case MODE_READWRITE:
                access = AFSPLUS_AROS_LOCK_SHARED;
                break;
            case EXCLUSIVE_LOCK:
            case MODE_NEWFILE:
                access = AFSPLUS_AROS_LOCK_EXCLUSIVE;
                break;
            default:
                error = ERROR_BAD_NUMBER;
                break;
            }
        if (error == 0 && (LONG)packet->dp_Arg1 == CHANGE_LOCK)
        {
            struct AfsplusArosNativeLock *lock = find_lock(context,
                (BPTR)packet->dp_Arg2);

            if (lock == NULL)
                error = ERROR_INVALID_LOCK;
            else
                error = afsplus_aros_change_lock_mode(context->filesystem,
                    lock->id, access);
            if (error == 0)
                lock->public_lock.fl_Access
                    = access == AFSPLUS_AROS_LOCK_EXCLUSIVE
                        ? EXCLUSIVE_LOCK : SHARED_LOCK;
        }
        else if (error == 0 && (LONG)packet->dp_Arg1 == CHANGE_FH)
        {
            struct FileHandle *public_file = packet->dp_Arg2 != 0
                ? (struct FileHandle *)BADDR((BPTR)packet->dp_Arg2) : NULL;
            struct AfsplusArosNativeFile *file = public_file != NULL
                ? find_file(context, (BPTR)public_file->fh_Arg1) : NULL;

            if (file == NULL)
                error = ERROR_INVALID_LOCK;
            else
                error = afsplus_aros_change_file_mode(context->filesystem,
                    file->id, access);
        }
        else if (error == 0)
            error = ERROR_BAD_NUMBER;
        if (error == 0)
            result = DOSTRUE;
        break;
    }
    case ACTION_ADD_NOTIFY:
    {
        struct NotifyRequest *request
            = (struct NotifyRequest *)packet->dp_Arg1;
        struct AfsplusArosNativeNotify *node = NULL;
        struct AfsplusResolvedParent object;
        uint32_t object_ready = 0;
        uint32_t length = 0;

        if (context->notify == NULL)
            error = ERROR_ACTION_NOT_KNOWN;
        if (error == 0)
            error = require_group(context, AFSPLUS_AROS_GROUP_NOTIFY);
        if (error == 0 && (request == NULL || request->nr_FullName == NULL))
            error = ERROR_REQUIRED_ARG_MISSING;
        if (error == 0 && notify_node(context, request) != NULL)
            error = ERROR_OBJECT_IN_USE;
        if (error == 0 && (request->nr_Flags & NRF_SUBTREE))
        {
            error = require_group(context, AFSPLUS_AROS_GROUP_SUBTREE);
            if ((request->nr_Flags & (NRF_SEND_MESSAGE | NRF_WAIT_REPLY
                        | NRF_SEND_SIGNAL)) != (NRF_SEND_MESSAGE | NRF_WAIT_REPLY))
                error = ERROR_BAD_NUMBER;
        }
        if (error == 0)
        {
            node = context->allocate(context->callback_context,
                sizeof(*node));
            if (node == NULL)
                error = ERROR_NO_FREE_STORE;
            else
                memset(node, 0, sizeof(*node));
        }
        if (error == 0 && (request->nr_Flags & (NRF_SEND_MESSAGE
                | NRF_WAIT_REPLY)) == (NRF_SEND_MESSAGE | NRF_WAIT_REPLY))
        {
            size_t size = (request->nr_Flags & NRF_SUBTREE)
                ? sizeof(struct NotifySubtreeMessage) : sizeof(struct NotifyMessage);

            node->reserved = context->allocate(context->callback_context, size);
            if (node->reserved == NULL)
                error = ERROR_NO_FREE_STORE;
            else
                node->reserved->nm_ExecMessage.mn_Length = (UWORD)size;
        }
        if (error == 0)
        {
            length = c_string_length((const uint8_t *)request->nr_FullName);
            error = resolve_named_object(context, 0,
                (const uint8_t *)request->nr_FullName, length, &object);
            object_ready = error == 0;
        }
        if (error == 0 && (request->nr_Flags & NRF_SUBTREE))
            error = afsplus_aros_subtree_add(context->filesystem, object.id,
                object.leaf, object.leaf_length, &node->watch);
        else if (error == 0)
            error = afsplus_aros_watch_add(context->filesystem, object.id,
                object.leaf, object.leaf_length, &node->watch);
        if (object_ready)
            release_temporary_lock(context, object.id, object.owned);
        if (error != 0)
        {
            if (node != NULL)
                free_notify_node(context, node);
            break;
        }
        node->request = request;
        node->next = context->notifies;
        context->notifies = node;
        /* nr_MsgCount belongs to the requester and the delivery side. */
        request->nr_Handler = context->handler_port;
        request->nr_Flags &= ~(NRF_SUBTREE_ACTIVE | NRF_MAGIC);
        if (request->nr_Flags & NRF_SUBTREE)
            request->nr_Flags |= NRF_SUBTREE_ACTIVE;
        result = DOSTRUE;
        if ((request->nr_Flags & NRF_NOTIFY_INITIAL) != 0)
        {
            uint64_t existing = 0;

            /* Subtree registration already verified directory existence. */
            if (request->nr_Flags & NRF_SUBTREE)
                initial_notify = request;
            else if (resolve_path_lock(context, 0,
                    (const uint8_t *)request->nr_FullName, length,
                    AFSPLUS_AROS_LOCK_SHARED, &existing) == 0)
            {
                release_temporary_lock(context, existing, existing != 0);
                initial_notify = request;
            }
        }
        break;
    }
    case ACTION_REMOVE_NOTIFY:
    {
        struct NotifyRequest *request
            = (struct NotifyRequest *)packet->dp_Arg1;
        struct AfsplusArosNativeNotify **link;

        error = ERROR_OBJECT_NOT_FOUND;
        for (link = &context->notifies; *link != NULL; link = &(*link)->next)
            if (request != NULL && (*link)->request == request)
            {
                struct AfsplusArosNativeNotify *node = *link;

                *link = node->next;
                request->nr_Flags &= ~(NRF_SUBTREE_ACTIVE | NRF_MAGIC);
                error = afsplus_aros_watch_remove(context->filesystem,
                    node->watch);
                free_notify_node(context, node);
                break;
            }
        if (error == 0)
            result = DOSTRUE;
        break;
    }
    default:
        error = ERROR_ACTION_NOT_KNOWN;
        break;
    }

    if (!deferred)
    {
        store_packet_result(packet, result, result64, error, packet64);
        count_packet(context, packet->dp_Type, error);
    }
    if (initial_notify != NULL)
        context->notify(context->callback_context, initial_notify);
    /* Whatever this packet released may be what an older one waits for. */
    if (released && context->parked_count != 0)
        retry_parked(context);
    deliver_notifications(context);
    return deferred ? AFSPLUS_AROS_PACKET_DEFERRED : 0;
}
