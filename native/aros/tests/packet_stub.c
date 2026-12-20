/* SPDX-License-Identifier: BSD-2-Clause */

#include "afsplus_packet.h"

#include <dos/dosasl.h>
#include <dos/exall.h>

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STUB_FILESYSTEM ((struct AfsplusAros *)(uintptr_t)UINT32_C(0x1000))
#define MAX_EVENTS 64

struct StubEvent {
    char operation;
    uint64_t base;
    uint32_t access;
    uint32_t length;
    uint8_t name[32];
};

static struct StubEvent events[MAX_EVENTS];
static size_t event_count;
static uint64_t next_lock = 10;
static uint64_t next_file = 100;
static uint64_t file_position;
static uint64_t file_size;
static uint32_t flush_count;
static uint32_t fsync_count;
static uint32_t close_count;
static uint32_t examine_count;
static uint32_t fail_allocations;
static uint32_t fail_notify_reserve;
static uint64_t created_lock_id;
/* Negative: examine_next yields "entry" forever (the single-entry cases).
 * Otherwise a directory of that many entries named e0, e1, ... */
static int32_t stub_directory_size = -1;
static int32_t stub_long_entry = -1;
static uint32_t stub_directory_wide;
static uint64_t stub_info_size = UINT64_C(0x100000002);
static uint64_t stub_info_blocks = UINT64_C(0x100000003);
static int32_t stub_directory_at;
static uint32_t rewind_count;
/* Index at which examine_next fails once with ERROR_SEEK_ERROR, or -1. */
static int32_t stub_directory_fail_at = -1;
static uint64_t stub_next_watch = 500;
static uint64_t stub_fired[4];
static uint32_t stub_fired_count;
static uint32_t stub_removed_watches;
/* Registered by the notify cases and still live when ACTION_DIE is tried. */
static struct NotifyRequest second;
static struct NotifyRequest *delivered[8];
static uint32_t delivered_count;
static uint64_t stub_groups = UINT64_C(0x1FFFF);
/* Non-zero: the whole-path resolution fails with this error. */
static int32_t stub_locate_path_error;
static uint32_t stub_revision = AFSPLUS_AROS_INTERFACE_REVISION;
static uint32_t stub_protect;
static uint32_t stub_protect_key;
static uint32_t stub_disk_readonly;
static uint32_t stub_disk_in_use=1;
static uint32_t format_calls;
static uint32_t format_failure;
static int32_t stub_label_error;
static uint8_t relabelled[16];
static uint32_t relabelled_length;
static uint32_t relabel_calls;
static char relabel_phases[8];
static int32_t stub_relabel_prepare_error;
static int32_t stub_record_error;
/* Lets a free succeed while locks still collide. */
static uint32_t stub_free_succeeds;
static uint64_t stub_record_offset;
static uint64_t stub_record_length;
static uint32_t stub_record_exclusive;
static int32_t stub_open_from_lock_error;
static int32_t stub_change_mode_error;
static uint32_t stub_changed_access;
static const char *stub_link_target = "";
static uint32_t stub_protection;
static uint32_t stub_owner_uid = 501;
static uint32_t stub_owner_gid = 70000;
static int64_t stub_modified_seconds;
static uint32_t stub_modified_nanoseconds;

void __assert(const char *expression, const char *file, unsigned int line)
{
    printf("assertion failed: %s (%s:%u)\n", expression, file, line);
    fflush(NULL);
    abort();
}

static void record(char operation, uint64_t base, const uint8_t *name,
    uint32_t length, uint32_t access)
{
    struct StubEvent *event;

    assert(event_count < MAX_EVENTS);
    assert(length <= sizeof(events[0].name));
    event = &events[event_count++];
    memset(event, 0, sizeof(*event));
    event->operation = operation;
    event->base = base;
    event->access = access;
    event->length = length;
    if (length != 0)
        memcpy(event->name, name, length);
}

static void reset_events(void)
{
    memset(events, 0, sizeof(events));
    event_count = 0;
}

static void *packet_allocate(void *context, size_t size)
{
    (void)context;
    if (fail_notify_reserve && size == sizeof(struct NotifySubtreeMessage))
        return NULL;
    if (fail_allocations != 0)
    {
        fail_allocations--;
        return NULL;
    }
    return calloc(1, size);
}

static void packet_free(void *context, void *allocation, size_t size)
{
    (void)context;
    (void)size;
    free(allocation);
}

static int32_t stub_minutes_west;
static int32_t packet_minutes_west(void *context)
{
    (void)context;
    return stub_minutes_west;
}

static int32_t packet_now(void *context, int64_t *seconds,
    uint32_t *nanoseconds)
{
    (void)context;
    *seconds = INT64_C(252547261);
    *nanoseconds = UINT32_C(40000000);
    return 0;
}

static void initialize_packet(struct DosPacket *packet, LONG action)
{
    memset(packet, 0, sizeof(*packet));
    packet->dp_Type = action;
}

static SIPTR packet_bstr(const char *text)
{
    return (SIPTR)MKBADDR((void *)text);
}

int32_t afsplus_aros_locate(struct AfsplusAros *filesystem,
    uint64_t base_lock, const uint8_t *name, uint32_t name_length,
    uint32_t access, uint64_t *output_lock)
{
    assert(filesystem == STUB_FILESYSTEM);
    record('L', base_lock, name, name_length, access);
    *output_lock = next_lock++;
    return 0;
}

int32_t afsplus_aros_locate_path(struct AfsplusAros *filesystem,
    uint64_t base, const uint8_t *path, uint32_t length, uint32_t access,
    uint64_t *output_lock)
{
    assert(filesystem == STUB_FILESYSTEM);
    record('A', base, path, length, access);
    if (stub_locate_path_error != 0)
        return stub_locate_path_error;
    *output_lock = next_lock++;
    return 0;
}

int32_t afsplus_aros_duplicate_lock(struct AfsplusAros *filesystem,
    uint64_t lock, uint64_t *output_lock)
{
    assert(filesystem == STUB_FILESYSTEM);
    record('D', lock, NULL, 0, 0);
    *output_lock = next_lock++;
    return 0;
}

int32_t afsplus_aros_parent_lock(struct AfsplusAros *filesystem,
    uint64_t lock, uint64_t *output_lock)
{
    assert(filesystem == STUB_FILESYSTEM);
    record('P', lock, NULL, 0, AFSPLUS_AROS_LOCK_SHARED);
    *output_lock = next_lock++;
    return 0;
}

int32_t afsplus_aros_parent_lock_with_access(struct AfsplusAros *filesystem,
    uint64_t lock, uint32_t access, uint64_t *output_lock)
{
    assert(filesystem == STUB_FILESYSTEM);
    record('P', lock, NULL, 0, access);
    *output_lock = next_lock++;
    return 0;
}

int32_t afsplus_aros_same_lock(struct AfsplusAros *filesystem,
    uint64_t first_lock, uint64_t second_lock, uint32_t *output_same)
{
    assert(filesystem == STUB_FILESYSTEM);
    *output_same = first_lock == second_lock;
    return 0;
}

int32_t afsplus_aros_free_lock(struct AfsplusAros *filesystem, uint64_t lock)
{
    assert(filesystem == STUB_FILESYSTEM);
    record('F', lock, NULL, 0, 0);
    return 0;
}

int32_t afsplus_aros_open(struct AfsplusAros *filesystem,
    uint64_t base_lock, const uint8_t *name, uint32_t name_length,
    uint32_t mode, int64_t now_seconds, uint32_t now_nanoseconds,
    uint64_t *output_file)
{
    assert(filesystem == STUB_FILESYSTEM);
    assert(now_seconds == INT64_C(252547261));
    assert(now_nanoseconds == UINT32_C(40000000));
    record('O', base_lock, name, name_length, mode);
    *output_file = next_file++;
    file_position = 0;
    file_size = 0;
    return 0;
}

int32_t afsplus_aros_parent_of_file(struct AfsplusAros *filesystem,
    uint64_t file, uint64_t *output_lock)
{
    assert(filesystem == STUB_FILESYSTEM);
    record('Q', file, NULL, 0, 0);
    *output_lock = next_lock++;
    return 0;
}

int32_t afsplus_aros_lock_from_file(struct AfsplusAros *filesystem,
    uint64_t file, uint64_t *output_lock)
{
    assert(filesystem == STUB_FILESYSTEM);
    record('K', file, NULL, 0, 0);
    *output_lock = next_lock++;
    return 0;
}

int32_t afsplus_aros_close(struct AfsplusAros *filesystem, uint64_t file)
{
    assert(filesystem == STUB_FILESYSTEM);
    assert(file >= 100);
    close_count++;
    return 0;
}

int32_t afsplus_aros_read(struct AfsplusAros *filesystem, uint64_t file,
    uint8_t *destination, uint32_t length, uint32_t *output_count)
{
    static const uint8_t contents[] = "hello";
    uint32_t remaining;
    uint32_t count;

    assert(filesystem == STUB_FILESYSTEM);
    assert(file >= 100);
    remaining = file_position < sizeof(contents) - 1
        ? (uint32_t)(sizeof(contents) - 1 - file_position) : 0;
    count = length < remaining ? length : remaining;
    if (count != 0)
        memcpy(destination, contents + file_position, count);
    file_position += count;
    *output_count = count;
    return 0;
}

int32_t afsplus_aros_write(struct AfsplusAros *filesystem, uint64_t file,
    const uint8_t *source, uint32_t length, int64_t now_seconds,
    uint32_t now_nanoseconds, uint32_t *output_count)
{
    assert(filesystem == STUB_FILESYSTEM);
    assert(file >= 100);
    assert(source != NULL || length == 0);
    assert(now_seconds == INT64_C(252547261));
    assert(now_nanoseconds == UINT32_C(40000000));
    file_position += length;
    if (file_size < file_position)
        file_size = file_position;
    *output_count = length;
    return 0;
}

int32_t afsplus_aros_seek(struct AfsplusAros *filesystem, uint64_t file,
    int64_t offset, uint32_t mode, uint64_t *output_old_position)
{
    uint64_t base;

    assert(filesystem == STUB_FILESYSTEM);
    assert(file >= 100);
    *output_old_position = file_position;
    base = mode == AFSPLUS_AROS_SEEK_BEGINNING ? 0
        : mode == AFSPLUS_AROS_SEEK_CURRENT ? file_position : file_size;
    assert(offset >= 0 || (uint64_t)(-offset) <= base);
    file_position = offset < 0 ? base - (uint64_t)(-offset)
        : base + (uint64_t)offset;
    return 0;
}

int32_t afsplus_aros_file_position(struct AfsplusAros *filesystem,
    uint64_t file, uint64_t *output_position)
{
    assert(filesystem == STUB_FILESYSTEM);
    assert(file >= 100);
    *output_position = file_position;
    return 0;
}

int32_t afsplus_aros_file_size(struct AfsplusAros *filesystem,
    uint64_t file, uint64_t *output_size)
{
    assert(filesystem == STUB_FILESYSTEM);
    assert(file >= 100);
    *output_size = file_size;
    return 0;
}

int32_t afsplus_aros_set_file_size(struct AfsplusAros *filesystem,
    uint64_t file, int64_t offset, uint32_t mode, int64_t now_seconds,
    uint32_t now_nanoseconds, uint64_t *output_size)
{
    uint64_t base;

    assert(filesystem == STUB_FILESYSTEM);
    assert(file >= 100);
    assert(now_seconds == INT64_C(252547261));
    assert(now_nanoseconds == UINT32_C(40000000));
    base = mode == AFSPLUS_AROS_SEEK_BEGINNING ? 0
        : mode == AFSPLUS_AROS_SEEK_CURRENT ? file_position : file_size;
    file_size = offset < 0 ? base - (uint64_t)(-offset)
        : base + (uint64_t)offset;
    *output_size = file_size;
    return 0;
}

int32_t afsplus_aros_fsync(struct AfsplusAros *filesystem, uint64_t file)
{
    assert(filesystem == STUB_FILESYSTEM);
    assert(file >= 100);
    fsync_count++;
    return 0;
}

int32_t afsplus_aros_flush(struct AfsplusAros *filesystem)
{
    assert(filesystem == STUB_FILESYSTEM);
    flush_count++;
    return 0;
}

int32_t afsplus_aros_create_directory(struct AfsplusAros *filesystem,
    uint64_t base_lock, const uint8_t *name, uint32_t name_length,
    int64_t now_seconds, uint32_t now_nanoseconds, uint64_t *output_lock)
{
    assert(filesystem == STUB_FILESYSTEM);
    assert(now_seconds == INT64_C(252547261));
    assert(now_nanoseconds == UINT32_C(40000000));
    record('C', base_lock, name, name_length, 0);
    *output_lock = next_lock++;
    created_lock_id = *output_lock;
    return 0;
}

int32_t afsplus_aros_delete_object(struct AfsplusAros *filesystem,
    uint64_t base_lock, const uint8_t *name, uint32_t name_length,
    int64_t now_seconds, uint32_t now_nanoseconds)
{
    assert(filesystem == STUB_FILESYSTEM);
    assert(now_seconds == INT64_C(252547261));
    assert(now_nanoseconds == UINT32_C(40000000));
    record('X', base_lock, name, name_length, 0);
    return 0;
}

int32_t afsplus_aros_rename(struct AfsplusAros *filesystem,
    uint64_t source_base_lock, const uint8_t *source_name,
    uint32_t source_name_length, uint64_t target_base_lock,
    const uint8_t *target_name, uint32_t target_name_length,
    int64_t now_seconds, uint32_t now_nanoseconds)
{
    assert(filesystem == STUB_FILESYSTEM);
    assert(now_seconds == INT64_C(252547261));
    assert(now_nanoseconds == UINT32_C(40000000));
    record('R', source_base_lock, source_name, source_name_length, 0);
    record('r', target_base_lock, target_name, target_name_length, 0);
    return 0;
}

int32_t afsplus_aros_make_hard_link(struct AfsplusAros *filesystem,
    uint64_t target_base_lock, const uint8_t *target_name,
    uint32_t target_name_length, uint64_t source_lock,
    int64_t now_seconds, uint32_t now_nanoseconds)
{
    assert(filesystem == STUB_FILESYSTEM);
    assert(now_seconds == INT64_C(252547261));
    assert(now_nanoseconds == UINT32_C(40000000));
    record('H', target_base_lock, target_name, target_name_length,
        (uint32_t)source_lock);
    return 0;
}

/* The identity the examined object reports; zero is "none known". */
static uint64_t stub_info_object_id;
static int32_t stub_examine_error;

static int32_t examine_common(struct AfsplusArosFileInfo *output,
    uint8_t *name, uint32_t name_capacity)
{
    static const uint8_t filename[] = "entry";

    assert(name_capacity >= sizeof(filename) - 1);
    examine_count++;
    if (stub_examine_error != 0)
        return stub_examine_error;
    memset(output, 0, sizeof(*output));
    output->object_id = stub_info_object_id;
    memcpy(name, filename, sizeof(filename) - 1);
    output->disk_key = UINT64_C(0x12345678);
    output->size = stub_info_size;
    output->blocks = stub_info_blocks;
    output->modified_seconds = INT64_C(252547261);
    output->modified_nanoseconds = UINT32_C(40000000);
    output->directory_entry_type = ST_FILE;
    output->entry_type = ST_FILE;
    output->name_length = sizeof(filename) - 1;
    output->owner_uid = stub_owner_uid;
    output->owner_gid = stub_owner_gid;
    return 0;
}

int32_t afsplus_aros_examine_lock(struct AfsplusAros *filesystem,
    uint64_t lock, struct AfsplusArosFileInfo *output,
    uint8_t *name, uint32_t name_capacity)
{
    assert(filesystem == STUB_FILESYSTEM);
    assert(lock != 0);
    return examine_common(output, name, name_capacity);
}

int32_t afsplus_aros_examine_file(struct AfsplusAros *filesystem,
    uint64_t file, struct AfsplusArosFileInfo *output,
    uint8_t *name, uint32_t name_capacity)
{
    assert(filesystem == STUB_FILESYSTEM);
    assert(file >= 100);
    return examine_common(output, name, name_capacity);
}

int32_t afsplus_aros_examine_next(struct AfsplusAros *filesystem,
    uint64_t lock, struct AfsplusArosFileInfo *output,
    uint8_t *name, uint32_t name_capacity)
{
    assert(filesystem == STUB_FILESYSTEM);
    assert(lock != 0);
    assert(name_capacity == MAXFILENAMELENGTH - 1
        || name_capacity == AFSPLUS_EXT_NAME_MAX);
    if (stub_directory_size >= 0)
    {
        int32_t error;

        if (stub_directory_at >= stub_directory_size)
            return ERROR_NO_MORE_ENTRIES;
        if (stub_directory_at == stub_directory_fail_at)
        {
            stub_directory_fail_at = -1;
            return ERROR_SEEK_ERROR;
        }
        error = examine_common(output, name, name_capacity);
        name[0] = 'e';
        name[1] = (uint8_t)('0' + stub_directory_at);
        output->name_length = 2;
        if (stub_directory_at == stub_long_entry)
        {
            if (name_capacity < 255)
                return ERROR_OBJECT_TOO_LARGE;
            memset(name, 'x', 255);
            output->name_length = 255;
        }
        /* ExNext reports fib_DirEntryType from directory_entry_type, and
         * ExAll must agree with it; the two fields differ on purpose. */
        output->directory_entry_type = ST_LINKFILE;
        output->entry_type = ST_FILE;
        output->size = stub_directory_wide == 2 ? UINT64_C(2147483648)
            : stub_directory_wide ? UINT64_C(0x100000007)
            : (uint64_t)stub_directory_at + 10;
        output->protection = UINT32_C(0x40) + (uint32_t)stub_directory_at;
        output->owner_uid = stub_owner_uid;
        output->owner_gid = stub_owner_gid;
        stub_directory_at++;
        return error;
    }
    return examine_common(output, name, name_capacity);
}

int32_t afsplus_aros_rewind_directory(struct AfsplusAros *filesystem,
    uint64_t lock)
{
    assert(filesystem == STUB_FILESYSTEM);
    assert(lock != 0);
    rewind_count++;
    stub_directory_at = 0;
    return 0;
}

int32_t afsplus_aros_disk_info(struct AfsplusAros *filesystem,
    struct AfsplusArosDiskInfo *output)
{
    assert(filesystem == STUB_FILESYSTEM);
    memset(output, 0, sizeof(*output));
    output->total_blocks = UINT64_C(0x100000005);
    output->used_blocks = UINT64_C(0x100000004);
    output->bytes_per_block = 4096;
    output->disk_type = (int32_t)UINT32_C(0x4146532b);
    output->in_use = stub_disk_in_use;
    output->write_protected = stub_disk_readonly;
    return 0;
}

int32_t afsplus_aros_interface(struct AfsplusArosInterface *output)
{
    assert(output->struct_size == sizeof(*output));
    output->abi_version = AFSPLUS_AROS_ABI_VERSION;
    output->interface_revision = stub_revision;
    output->groups = stub_groups;
    return 0;
}

/* The comment the fake filesystem stores for every object. */
static uint8_t stub_comment[256];
static uint32_t stub_comment_length;
static int32_t stub_comment_error;

static int32_t comment_common(uint8_t *comment, uint32_t capacity,
    uint32_t *output_length)
{
    uint32_t length = stub_comment_length < capacity
        ? stub_comment_length : capacity;

    if (stub_comment_error != 0)
        return stub_comment_error;
    /* The packet layer always offers exactly the width of fib_Comment. */
    assert(capacity == 79);
    memcpy(comment, stub_comment, length);
    *output_length = length;
    return 0;
}

int32_t afsplus_aros_comment(struct AfsplusAros *filesystem,
    uint64_t base_lock, const uint8_t *name, uint32_t name_length,
    uint8_t *comment, uint32_t comment_capacity, uint32_t *output_length)
{
    assert(filesystem == STUB_FILESYSTEM);
    assert(base_lock != 0);
    record('c', base_lock, name, name_length, 0);
    return comment_common(comment, comment_capacity, output_length);
}

int32_t afsplus_aros_file_comment(struct AfsplusAros *filesystem,
    uint64_t file, uint8_t *comment, uint32_t comment_capacity,
    uint32_t *output_length)
{
    assert(filesystem == STUB_FILESYSTEM);
    assert(file >= 100);
    record('c', file, NULL, 0, 1);
    return comment_common(comment, comment_capacity, output_length);
}

int32_t afsplus_aros_set_comment(struct AfsplusAros *filesystem,
    uint64_t base_lock, const uint8_t *name, uint32_t name_length,
    const uint8_t *comment, uint32_t comment_length,
    int64_t now_seconds, uint32_t now_nanoseconds)
{
    assert(filesystem == STUB_FILESYSTEM);
    assert(now_seconds == INT64_C(252547261));
    assert(now_nanoseconds == UINT32_C(40000000));
    assert(comment_length <= 79);
    record('C', base_lock, name, name_length, 0);
    memcpy(stub_comment, comment, comment_length);
    stub_comment_length = comment_length;
    return 0;
}

int32_t afsplus_aros_set_owner(struct AfsplusAros *filesystem,
    uint64_t base_lock, const uint8_t *name, uint32_t name_length,
    uint32_t owner_uid, uint32_t owner_gid,
    int64_t now_seconds, uint32_t now_nanoseconds)
{
    assert(filesystem == STUB_FILESYSTEM);
    assert(now_seconds == INT64_C(252547261));
    assert(now_nanoseconds == UINT32_C(40000000));
    record('u', base_lock, name, name_length, 0);
    stub_owner_uid = owner_uid;
    stub_owner_gid = owner_gid;
    return 0;
}

int32_t afsplus_aros_set_protection(struct AfsplusAros *filesystem,
    uint64_t base_lock, const uint8_t *name, uint32_t name_length,
    uint32_t protection, int64_t now_seconds, uint32_t now_nanoseconds)
{
    assert(filesystem == STUB_FILESYSTEM);
    assert(now_seconds == INT64_C(252547261));
    assert(now_nanoseconds == UINT32_C(40000000));
    record('p', base_lock, name, name_length, 0);
    stub_protection = protection;
    return 0;
}

int32_t afsplus_aros_set_modified(struct AfsplusAros *filesystem,
    uint64_t base_lock, const uint8_t *name, uint32_t name_length,
    int64_t modified_seconds, uint32_t modified_nanoseconds,
    int64_t now_seconds, uint32_t now_nanoseconds)
{
    assert(filesystem == STUB_FILESYSTEM);
    assert(now_seconds == INT64_C(252547261));
    assert(now_nanoseconds == UINT32_C(40000000));
    record('d', base_lock, name, name_length, 0);
    stub_modified_seconds = modified_seconds;
    stub_modified_nanoseconds = modified_nanoseconds;
    return 0;
}

int32_t afsplus_aros_make_soft_link(struct AfsplusAros *filesystem,
    uint64_t base_lock, const uint8_t *name, uint32_t name_length,
    const uint8_t *target, uint32_t target_length,
    int64_t now_seconds, uint32_t now_nanoseconds)
{
    assert(filesystem == STUB_FILESYSTEM);
    assert(now_seconds == INT64_C(252547261));
    assert(now_nanoseconds == UINT32_C(40000000));
    record('S', base_lock, name, name_length, 0);
    record('s', 0, target, target_length, 0);
    return 0;
}

/* Only the component "link" is a soft link in the stub namespace. */
int32_t afsplus_aros_read_soft_link(struct AfsplusAros *filesystem,
    uint64_t base_lock, const uint8_t *name, uint32_t name_length,
    uint8_t *target, uint32_t target_capacity, uint32_t *output_required)
{
    uint32_t length = (uint32_t)strlen(stub_link_target);

    assert(filesystem == STUB_FILESYSTEM);
    (void)base_lock;
    if (name_length != 4 || memcmp(name, "link", 4) != 0)
        return ERROR_OBJECT_WRONG_TYPE;
    if (length <= target_capacity)
        memcpy(target, stub_link_target, length);
    *output_required = length;
    return 0;
}

int32_t afsplus_aros_watch_add(struct AfsplusAros *filesystem,
    uint64_t base_lock, const uint8_t *name, uint32_t name_length,
    uint64_t *output_watch)
{
    assert(filesystem == STUB_FILESYSTEM);
    record('W', base_lock, name, name_length, 0);
    *output_watch = stub_next_watch++;
    return 0;
}

static uint32_t stub_rescan;

int32_t afsplus_aros_subtree_add(struct AfsplusAros *filesystem,
    uint64_t base_lock, const uint8_t *name, uint32_t name_length,
    uint64_t *output_watch)
{
    stub_rescan = 1;
    return afsplus_aros_watch_add(filesystem, base_lock, name, name_length,
        output_watch);
}

int32_t afsplus_aros_subtree_path(struct AfsplusAros *filesystem,
    uint64_t watch, uint8_t *destination, uint32_t capacity,
    uint32_t *output_length)
{
    assert(filesystem == STUB_FILESYSTEM && watch >= 500);
    assert(capacity >= 5);
    *output_length = stub_rescan ? 0 : 5;
    memcpy(destination, "src/x", *output_length);
    return 0;
}

int32_t afsplus_aros_watch_remove(struct AfsplusAros *filesystem,
    uint64_t watch)
{
    assert(filesystem == STUB_FILESYSTEM);
    assert(watch >= 500);
    stub_removed_watches++;
    return 0;
}

int32_t afsplus_aros_watch_drain(struct AfsplusAros *filesystem,
    uint64_t *watches, uint32_t capacity, uint32_t *output_count)
{
    uint32_t i;

    assert(filesystem == STUB_FILESYSTEM);
    assert(capacity >= stub_fired_count);
    for (i = 0; i < stub_fired_count; i++)
        watches[i] = stub_fired[i];
    *output_count = stub_fired_count;
    stub_fired_count = 0;
    return 0;
}

int32_t afsplus_aros_set_volume_label(struct AfsplusAros *filesystem,
    const uint8_t *label, uint32_t label_length, int64_t now_seconds,
    uint32_t now_nanoseconds)
{
    assert(filesystem == STUB_FILESYSTEM);
    assert(now_seconds == INT64_C(252547261));
    assert(now_nanoseconds == UINT32_C(40000000));
    record('V', 0, label, label_length, 0);
    return stub_label_error;
}

/* Fakes of the 64-bit groups the extension packet reaches. Each records the
 * object it was given and echoes its scalar arguments into ext_seen. */
static uint64_t ext_seen[5];
static int32_t ext_error;

static int32_t ext_call(char operation, uint64_t object, const uint8_t *name,
    uint32_t name_length, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    record(operation, object, name, name_length, 0);
    ext_seen[0] = a;
    ext_seen[1] = b;
    ext_seen[2] = c;
    ext_seen[3] = d;
    return ext_error;
}

/* The application's report buffer, which no entry point may be handed. */
static uint8_t *ext_caller_buffer;

int32_t afsplus_aros_capabilities(struct AfsplusAros *filesystem,
    struct AfsplusArosCapabilities *output)
{
    assert(filesystem == STUB_FILESYSTEM);
    assert((uint8_t *)output != ext_caller_buffer);
    /* Another task enlarges the declared size while the packet is here. */
    if (ext_caller_buffer != NULL)
    {
        uint32_t huge = UINT32_C(0xFFFFFFF0);

        memcpy(ext_caller_buffer, &huge, sizeof(huge));
    }
    /* The entry point's own floor, as afsplus_aros.h states it. */
    if (output->struct_size < AFSPLUS_AROS_CAPABILITIES_FIRST_LAYOUT)
        return ERROR_BAD_NUMBER;
    /* It fills what it knows and stores that size, never the caller's. */
    output->struct_size = sizeof(*output);
    output->mount_mode = 77;
    return ext_call('1', 0, NULL, 0, output->struct_size, 0, 0, 0);
}

int32_t afsplus_aros_read_at(struct AfsplusAros *filesystem, uint64_t file,
    uint64_t offset, uint8_t *destination, uint32_t length,
    uint32_t *output_count)
{
    assert(filesystem == STUB_FILESYSTEM);
    if (ext_error == 0 && length >= 2)
    {
        destination[0] = 'o';
        destination[1] = 'k';
        *output_count = 2;
    }
    return ext_call('2', file, NULL, 0, offset, length, 0, 0);
}

int32_t afsplus_aros_write_at(struct AfsplusAros *filesystem, uint64_t file,
    uint64_t offset, const uint8_t *source, uint32_t length,
    int64_t now_seconds, uint32_t now_nanoseconds, uint32_t *output_count)
{
    assert(filesystem == STUB_FILESYSTEM);
    assert(now_seconds == INT64_C(252547261));
    assert(now_nanoseconds == UINT32_C(40000000));
    *output_count = length;
    return ext_call('3', file, source, length, offset, length, 0, 0);
}

int32_t afsplus_aros_clone_file(struct AfsplusAros *filesystem,
    uint64_t source_lock, uint64_t target_base_lock,
    const uint8_t *target_name, uint32_t target_name_length,
    int64_t now_seconds, uint32_t now_nanoseconds)
{
    assert(filesystem == STUB_FILESYSTEM);
    assert(now_seconds == INT64_C(252547261));
    (void)now_nanoseconds;
    return ext_call('4', source_lock, target_name, target_name_length,
        target_base_lock, 0, 0, 0);
}

int32_t afsplus_aros_clone_range(struct AfsplusAros *filesystem,
    uint64_t source_file, uint64_t source_offset, uint64_t target_file,
    uint64_t target_offset, uint64_t length, int64_t now_seconds,
    uint32_t now_nanoseconds)
{
    assert(filesystem == STUB_FILESYSTEM);
    assert(now_seconds == INT64_C(252547261));
    (void)now_nanoseconds;
    return ext_call('5', source_file, NULL, 0, source_offset, target_file,
        target_offset, length);
}

int32_t afsplus_aros_preallocate(struct AfsplusAros *filesystem,
    uint64_t file, uint64_t offset, uint64_t length, int64_t now_seconds,
    uint32_t now_nanoseconds)
{
    assert(filesystem == STUB_FILESYSTEM);
    assert(now_seconds == INT64_C(252547261));
    (void)now_nanoseconds;
    return ext_call('6', file, NULL, 0, offset, length, 0, 0);
}

int32_t afsplus_aros_replace(struct AfsplusAros *filesystem,
    uint64_t source_base_lock, const uint8_t *source_name,
    uint32_t source_name_length, uint64_t target_base_lock,
    const uint8_t *target_name, uint32_t target_name_length,
    int64_t now_seconds, uint32_t now_nanoseconds)
{
    assert(filesystem == STUB_FILESYSTEM);
    assert(now_seconds == INT64_C(252547261));
    (void)now_nanoseconds;
    ext_seen[4] = target_name_length == 3
        && memcmp(target_name, "new", 3) == 0;
    return ext_call('7', source_base_lock, source_name, source_name_length,
        target_base_lock, 0, 0, 0);
}

int32_t afsplus_aros_advise(struct AfsplusAros *filesystem, uint64_t file,
    uint64_t offset, uint64_t length, uint32_t hint, uint32_t *output_effect)
{
    assert(filesystem == STUB_FILESYSTEM);
    *output_effect = 9;
    return ext_call('8', file, NULL, 0, offset, length, hint, 0);
}

int32_t afsplus_aros_info_json(struct AfsplusAros *filesystem,
    uint8_t *buffer, uint32_t capacity, uint32_t *output_required)
{
    assert(filesystem == STUB_FILESYSTEM);
    *output_required = 4;
    if (capacity >= 4)
        memcpy(buffer, "{\"a\"", 4);
    return ext_call('9', 0, NULL, 0, capacity, 0, 0, 0);
}

static uint32_t stub_cache_blocks = 64;
static uint32_t stub_cache_calls;

int32_t afsplus_aros_counters(struct AfsplusAros *filesystem,
    struct AfsplusArosCounters *output)
{
    assert(filesystem == STUB_FILESYSTEM);
    output->cache_blocks = stub_cache_blocks;
    return ext_call('a', 0, NULL, 0, output->struct_size, 0, 0, 0);
}

int32_t afsplus_aros_set_cache_blocks(struct AfsplusAros *filesystem,
    uint32_t blocks, uint32_t *output_blocks)
{
    assert(filesystem == STUB_FILESYSTEM);
    stub_cache_calls++;
    /* The library bounds a request by the volume size. */
    stub_cache_blocks = blocks > 8192 ? 8192 : blocks;
    *output_blocks = stub_cache_blocks;
    return 0;
}

static uint64_t stub_health_dropped = 7;

int32_t afsplus_aros_health(struct AfsplusAros *filesystem,
    struct AfsplusArosHealth *output)
{
    assert(filesystem == STUB_FILESYSTEM);
    output->events_dropped = stub_health_dropped;
    return ext_call('b', 0, NULL, 0, output->struct_size, 0, 0, 0);
}

int32_t afsplus_aros_health_events(struct AfsplusAros *filesystem,
    struct AfsplusArosHealthEvent *events, uint32_t capacity,
    uint32_t *output_count)
{
    uint32_t index;

    assert(filesystem == STUB_FILESYSTEM);
    if (ext_error != 0)
        return ext_error;
    /* Two events, or as many as the caller can take. */
    *output_count = capacity < 2 ? capacity : 2;
    for (index = 0; index < *output_count; index++)
    {
        memset(&events[index], 0, sizeof(events[index]));
        events[index].sequence = index + 1;
        events[index].kind = AFSPLUS_AROS_HEALTH_EVENT_DEVICE_ERROR;
    }
    return ext_call('h', 0, NULL, 0, capacity, 0, 0, 0);
}

int32_t afsplus_aros_trace_counters(struct AfsplusAros *filesystem,
    struct AfsplusArosTraceCounters *output)
{
    assert(filesystem == STUB_FILESYSTEM);
    output->attached = 1;
    output->delivered = 11;
    return ext_call('t', 0, NULL, 0, output->struct_size, 0, 0, 0);
}

/* The handler's ring, as the packet layer sees it through the callback. */
static struct afsp_trace_event stub_trace[3];
static uint32_t stub_trace_count = 3;

static uint32_t stub_trace_take(void *context,
    struct afsp_trace_event *events, uint32_t capacity, uint64_t *dropped)
{
    uint32_t taken = capacity < stub_trace_count
        ? capacity : stub_trace_count;
    uint32_t index;

    (void)context;
    (void)stub_trace;
    *dropped = 5;
    for (index = 0; index < taken; index++)
    {
        memset(&events[index], 0, sizeof(events[index]));
        events[index].sequence = index + 1;
        events[index].timestamp = 1000 + index;
    }
    stub_trace_count -= taken;
    return taken;
}

int32_t afsplus_aros_dir_open(struct AfsplusAros *filesystem,
    uint64_t base_lock, uint64_t *output_dir)
{
    assert(filesystem == STUB_FILESYSTEM);
    *output_dir = UINT64_C(0x5000);
    return ext_call('i', base_lock, NULL, 0, 0, 0, 0, 0);
}

int32_t afsplus_aros_dir_read(struct AfsplusAros *filesystem, uint64_t dir,
    uint8_t *buffer, uint32_t capacity, uint32_t max_entries,
    uint32_t *output_count, uint32_t *output_eof)
{
    struct AfsplusArosDirEntry record;

    assert(filesystem == STUB_FILESYSTEM);
    if (ext_error != 0)
        return ext_error;
    /* One record, "e0", when it fits. */
    memset(&record, 0, sizeof(record));
    record.object_id = 42;
    record.name_length = 2;
    record.record_length = sizeof(record) + 8;
    *output_count = 0;
    *output_eof = 1;
    if (capacity >= record.record_length && max_entries != 0)
    {
        memcpy(buffer, &record, sizeof(record));
        memcpy(buffer + sizeof(record), "e0", 2);
        *output_count = 1;
    }
    return ext_call('j', dir, NULL, 0, capacity, max_entries, 0, 0);
}

int32_t afsplus_aros_dir_close(struct AfsplusAros *filesystem, uint64_t dir)
{
    assert(filesystem == STUB_FILESYSTEM);
    return ext_call('k', dir, NULL, 0, 0, 0, 0, 0);
}

int32_t afsplus_aros_extent_map(struct AfsplusAros *filesystem,
    uint64_t file, uint64_t offset, uint64_t length,
    struct AfsplusArosExtent *extents, uint32_t capacity,
    uint32_t *output_count, uint32_t *output_complete,
    uint64_t *output_next_offset)
{
    assert(filesystem == STUB_FILESYSTEM);
    (void)extents;
    /* The entry point's own range, as afsplus_aros.h states it. */
    if (capacity == 0 || capacity > 64)
        return ERROR_BAD_NUMBER;
    *output_count = capacity;
    *output_complete = 1;
    *output_next_offset = offset + length;
    return ext_call('c', file, NULL, 0, offset, length, capacity, 0);
}

int32_t afsplus_aros_lookup_id(struct AfsplusAros *filesystem,
    uint64_t base_lock, const uint8_t *name, uint32_t name_length,
    uint64_t *output_object_id)
{
    assert(filesystem == STUB_FILESYSTEM);
    *output_object_id = UINT64_C(0x1122334455);
    return ext_call('d', base_lock, name, name_length, 0, 0, 0, 0);
}

int32_t afsplus_aros_stat_id(struct AfsplusAros *filesystem,
    uint64_t object_id, struct AfsplusArosStat *output)
{
    assert(filesystem == STUB_FILESYSTEM);
    return ext_call('e', 0, NULL, 0, object_id, output->struct_size, 0, 0);
}

/* Host memory with an inaccessible page behind it, declared here because the
 * matrix compiles against the AROS C library headers. */
void *mmap(void *address, size_t length, int protection, int flags, int fd,
    long long offset);
int mprotect(void *address, size_t length, int protection);
#ifdef __APPLE__
#define STUB_MAP_ANON_PRIVATE (0x1000 | 0x0002)
#else
#define STUB_MAP_ANON_PRIVATE (0x20 | 0x02)
#endif
#define STUB_GUARD_PAGE 65536

/* The last `size` readable bytes before a page that faults on any access. */
static uint8_t *before_guard_page(size_t size)
{
    uint8_t *region = mmap(NULL, 2 * STUB_GUARD_PAGE, 3,
        STUB_MAP_ANON_PRIVATE, -1, 0);

    assert(region != (uint8_t *)-1 && region != NULL);
    assert(mprotect(region + STUB_GUARD_PAGE, STUB_GUARD_PAGE, 0) == 0);
    return region + STUB_GUARD_PAGE - size;
}

/* The attribute the fake volume holds, as afsplus_aros.h describes the
 * calls: the size always, the bytes only when they fit. */
static const uint8_t stub_attribute[] = "DONOTWAIT";
static uint8_t stub_set_value[16];
static uint32_t stub_set_length;
static uint32_t stub_set_mode;

int32_t afsplus_aros_get_attribute(struct AfsplusAros *filesystem,
    uint64_t base_lock, const uint8_t *name, uint32_t name_length,
    const uint8_t *attribute, uint32_t attribute_length, uint8_t *value,
    uint32_t value_capacity, uint32_t *output_required)
{
    assert(filesystem == STUB_FILESYSTEM);
    record('g', base_lock, attribute, attribute_length, name_length);
    (void)name;
    if (ext_error != 0)
        return ext_error;
    *output_required = sizeof(stub_attribute) - 1;
    if (value_capacity >= sizeof(stub_attribute) - 1)
        memcpy(value, stub_attribute, sizeof(stub_attribute) - 1);
    return 0;
}

int32_t afsplus_aros_list_attributes(struct AfsplusAros *filesystem,
    uint64_t base_lock, const uint8_t *name, uint32_t name_length,
    uint8_t *names, uint32_t names_capacity, uint32_t *output_required)
{
    static const uint8_t list[] = "aros.tooltype\0user.kind";

    assert(filesystem == STUB_FILESYSTEM);
    record('l', base_lock, name, name_length, 0);
    *output_required = sizeof(list);
    if (names_capacity >= sizeof(list))
        memcpy(names, list, sizeof(list));
    return ext_error;
}

int32_t afsplus_aros_set_attribute(struct AfsplusAros *filesystem,
    uint64_t base_lock, const uint8_t *name, uint32_t name_length,
    const uint8_t *attribute, uint32_t attribute_length,
    const uint8_t *value, uint32_t value_length, uint32_t mode,
    int64_t now_seconds, uint32_t now_nanoseconds)
{
    assert(filesystem == STUB_FILESYSTEM);
    assert(now_seconds == INT64_C(252547261));
    (void)now_nanoseconds;
    (void)name;
    record('s', base_lock, attribute, attribute_length, name_length);
    assert(value_length <= sizeof(stub_set_value));
    memcpy(stub_set_value, value, value_length);
    stub_set_length = value_length;
    stub_set_mode = mode;
    return ext_error;
}

static struct DosPacket *completed[24];
static size_t completed_count;

static void packet_complete(void *context, struct DosPacket *packet)
{
    (void)context;
    assert(completed_count < sizeof(completed) / sizeof(completed[0]));
    completed[completed_count++] = packet;
}

static int32_t packet_relabel(void *context, uint32_t phase,
    const uint8_t *name, uint32_t name_length)
{
    (void)context;
    assert(relabel_calls < sizeof(relabel_phases) - 1);
    relabel_phases[relabel_calls++] = "PCA"[phase];
    if (phase == AFSPLUS_AROS_RELABEL_PREPARE)
        return stub_relabel_prepare_error;
    if (phase == AFSPLUS_AROS_RELABEL_COMMIT)
    {
        assert(name_length <= sizeof(relabelled));
        memcpy(relabelled, name, name_length);
        relabelled_length = name_length;
    }
    return 0;
}

static void packet_notify(void *context, struct NotifyRequest *request)
{
    (void)context;
    assert(delivered_count < 8);
    delivered[delivered_count++] = request;
}

int32_t afsplus_aros_open_from_lock(struct AfsplusAros *filesystem,
    uint64_t lock, uint64_t *output_file)
{
    assert(filesystem == STUB_FILESYSTEM);
    record('O', lock, NULL, 0, 0);
    if (stub_open_from_lock_error != 0)
        return stub_open_from_lock_error;
    *output_file = next_file++;
    return 0;
}

int32_t afsplus_aros_change_lock_mode(struct AfsplusAros *filesystem,
    uint64_t lock, uint32_t access)
{
    assert(filesystem == STUB_FILESYSTEM);
    record('m', lock, NULL, 0, access);
    stub_changed_access = access;
    return stub_change_mode_error;
}

int32_t afsplus_aros_change_file_mode(struct AfsplusAros *filesystem,
    uint64_t file, uint32_t access)
{
    assert(filesystem == STUB_FILESYSTEM);
    record('M', file, NULL, 0, access);
    stub_changed_access = access;
    return stub_change_mode_error;
}

int32_t afsplus_aros_set_write_protect(struct AfsplusAros *filesystem,
    uint32_t protect, uint32_t key)
{
    assert(filesystem == STUB_FILESYSTEM);
    record('w', 0, NULL, 0, protect);
    if (!protect && key != stub_protect_key)
        return ERROR_DISK_WRITE_PROTECTED;
    stub_protect = protect;
    stub_protect_key = key;
    return 0;
}

int32_t afsplus_aros_lock_record(struct AfsplusAros *filesystem,
    uint64_t file, uint64_t offset, uint64_t length, uint32_t exclusive)
{
    assert(filesystem == STUB_FILESYSTEM);
    record('k', file, NULL, 0, exclusive);
    stub_record_offset = offset;
    stub_record_length = length;
    stub_record_exclusive = exclusive;
    return stub_record_error;
}

int32_t afsplus_aros_free_record(struct AfsplusAros *filesystem,
    uint64_t file, uint64_t offset, uint64_t length)
{
    assert(filesystem == STUB_FILESYSTEM);
    record('u', file, NULL, 0, 0);
    stub_record_offset = offset;
    stub_record_length = length;
    return stub_free_succeeds ? 0 : stub_record_error;
}

static void assert_event(size_t index, char operation, const char *name,
    uint32_t access)
{
    size_t length = strlen(name);

    assert(index < event_count);
    assert(events[index].operation == operation);
    assert(events[index].length == length);
    assert(memcmp(events[index].name, name, length) == 0);
    assert(events[index].access == access);
}

static int32_t packet_format(void *context, const uint8_t *name,
    uint32_t length, uint32_t dos_type, struct AfsplusAros **filesystem,
    BPTR *volume_node)
{
    (void)context;
    assert(dos_type == UINT32_C(0x4146532b));
    assert(length == 5 && memcmp(name, "Fresh", 5) == 0);
    format_calls++;
    *filesystem = format_failure ? NULL : STUB_FILESYSTEM;
    *volume_node = format_failure ? BNULL
        : MKBADDR((void *)(uintptr_t)UINT32_C(0x3000));
    return format_failure ? ERROR_SEEK_ERROR : 0;
}

static void blank_medium_format_packets(struct AfsplusArosPacketConfig config)
{
    struct AfsplusArosPacketContext *context = NULL;
    struct DosPacket packet;
    struct InfoData disk;
    BPTR lock;

    config.filesystem = NULL;
    config.volume_node = BNULL;
    config.format = packet_format;
    assert(afsplus_aros_packet_create(&config, &context) == 0);
    initialize_packet(&packet, ACTION_INFO64);
    packet.dp_Arg1 = (SIPTR)UINT32_C(0x12345);
    packet.dp_Arg2 = 1;
    packet.dp_Arg3 = 16;
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSFALSE && packet.dp_Res2 == ERROR_INVALID_LOCK);
    initialize_packet(&packet, ACTION_DISK_INFO);
    packet.dp_Arg1 = (SIPTR)MKBADDR(&disk);
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
    assert(disk.id_DiskType == ID_NOT_REALLY_DOS);
    assert(disk.id_VolumeNode == BNULL);
    initialize_packet(&packet, ACTION_LOCATE_OBJECT);
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSFALSE && packet.dp_Res2 == ERROR_NOT_A_DOS_DISK);
    initialize_packet(&packet, ACTION_INHIBIT);
    packet.dp_Arg1 = DOSTRUE;
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
    initialize_packet(&packet, ACTION_FORMAT);
    packet.dp_Arg1 = packet_bstr("Fresh");
    packet.dp_Arg2 = UINT32_C(0x444f5301);
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res2 == ERROR_BAD_NUMBER && format_calls == 0);
    packet.dp_Arg2 = UINT32_C(0x4146532b);
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0 && format_calls == 1);
    initialize_packet(&packet, ACTION_CURRENT_VOLUME);
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == (SIPTR)MKBADDR((void *)(uintptr_t)UINT32_C(0x3000)));
    initialize_packet(&packet, ACTION_INHIBIT);
    packet.dp_Arg1 = DOSFALSE;
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE);
    initialize_packet(&packet, ACTION_LOCATE_OBJECT);
    packet.dp_Arg2 = packet_bstr("");
    packet.dp_Arg3 = SHARED_LOCK;
    event_count = 0;
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res2 == 0 && packet.dp_Res1 != 0);
    lock = (BPTR)packet.dp_Res1;
    initialize_packet(&packet, ACTION_FORMAT);
    packet.dp_Arg1 = packet_bstr("Fresh");
    packet.dp_Arg2 = UINT32_C(0x4146532b);
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res2 == ERROR_OBJECT_IN_USE && format_calls == 1);
    initialize_packet(&packet, ACTION_FREE_LOCK);
    packet.dp_Arg1 = (SIPTR)lock;
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res2 == 0);
    stub_disk_readonly = 1;
    initialize_packet(&packet, ACTION_FORMAT);
    packet.dp_Arg1 = packet_bstr("Fresh");
    packet.dp_Arg2 = UINT32_C(0x4146532b);
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res2 == ERROR_DISK_WRITE_PROTECTED && format_calls == 1);
    stub_disk_readonly = 0;
    format_failure = 1;
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res2 == ERROR_SEEK_ERROR && format_calls == 2);
    initialize_packet(&packet, ACTION_DISK_TYPE);
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == ID_NOT_REALLY_DOS);
    initialize_packet(&packet, ACTION_DIE);
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE && afsplus_aros_packet_should_quit(context));
    assert(afsplus_aros_packet_destroy(context) == 0);
}

static uint32_t snapshot_calls;
static uint32_t snapshot_allow = 1;
static uint32_t restore_allow = 1;
static int32_t restore_result;
static int32_t authorize_restore(void *ctx, const struct DosPacket *packet)
{ (void)ctx; assert(packet != NULL); return restore_allow ? 0 : ERROR_READ_PROTECTED; }
static int32_t authorize_backup(void *ctx, const struct DosPacket *packet)
{ (void)ctx; assert(packet != NULL); return snapshot_allow ? 0 : ERROR_READ_PROTECTED; }
int32_t afsplus_aros_snapshot_create(struct AfsplusAros *f, int64_t s, uint32_t n, uint64_t *out)
{ (void)f; (void)s; (void)n; snapshot_calls++; *out = 7; return 0; }
int32_t afsplus_aros_snapshot_delete(struct AfsplusAros *f, uint64_t id, int64_t s, uint32_t n)
{ (void)f; (void)s; (void)n; assert(id == 7); snapshot_calls++; return 0; }
int32_t afsplus_aros_snapshot_list(struct AfsplusAros *f, uint64_t low, uint8_t *b, uint32_t c, uint32_t l, uint32_t *out, uint64_t *next)
{ struct AfsplusArosSnapshotInfo info = {7, 12, 11}; (void)f; (void)low; assert(l == 1 && c >= sizeof(info)); memcpy(b, &info, sizeof(info)); *out = 1; *next = 0; snapshot_calls++; return 0; }
/* The bridge refuses a close by any task but the opener. */
static uint64_t snapshot_opener;
int32_t afsplus_aros_snapshot_open(struct AfsplusAros *f, uint64_t id, uint64_t owner, uint64_t *out)
{ (void)f; assert(id == 7); snapshot_opener = owner; *out = 99; stub_disk_in_use=1; snapshot_calls++; return 0; }
int32_t afsplus_aros_snapshot_close(struct AfsplusAros *f, uint64_t id, uint64_t owner)
{ (void)f; assert(id == 99); if (owner != snapshot_opener) return ERROR_INVALID_LOCK; stub_disk_in_use=0; snapshot_calls++; return 0; }
int32_t afsplus_aros_snapshot_lookup(struct AfsplusAros *f, uint64_t r, uint64_t d, const uint8_t *n, uint32_t l, uint64_t owner, uint64_t *out)
{ (void)f; (void)r; (void)d; (void)n; (void)l; (void)owner; *out = 3; snapshot_calls++; return 0; }
int32_t afsplus_aros_snapshot_read(struct AfsplusAros *f, uint64_t r, uint64_t o, uint64_t off, uint8_t *b, uint32_t c, uint64_t owner, uint32_t *out)
{ (void)f; (void)r; (void)o; (void)off; if (owner != snapshot_opener) return ERROR_INVALID_LOCK; assert(c >= 4); memcpy(b,"boot",4); *out = 4; snapshot_calls++; return 0; }
int32_t afsplus_aros_snapshot_stat(struct AfsplusAros *f, uint64_t r, uint64_t o, uint64_t owner, struct AfsplusArosStat *out)
{ (void)r; (void)owner; return afsplus_aros_stat_id(f,o,out); }
int32_t afsplus_aros_snapshot_dir_open(struct AfsplusAros *f, uint64_t r, uint64_t o, uint64_t owner, uint64_t *out)
{ (void)r; (void)owner; return afsplus_aros_dir_open(f,o,out); }
int32_t afsplus_aros_snapshot_dir_read(struct AfsplusAros *f, uint64_t d, uint8_t *b, uint32_t c, uint32_t l, uint64_t owner, uint32_t *out, uint32_t *eof)
{ (void)owner; return afsplus_aros_dir_read(f,d,b,c,l,out,eof); }
int32_t afsplus_aros_snapshot_dir_close(struct AfsplusAros *f, uint64_t d, uint64_t owner)
{ (void)owner; return afsplus_aros_dir_close(f,d); }
int32_t afsplus_aros_snapshot_restore_file(struct AfsplusAros *f, uint64_t r, uint64_t s, uint64_t d, const uint8_t *name, uint32_t len, int64_t sec, uint32_t ns, uint64_t owner, uint64_t *out)
{ (void)f; (void)r; (void)s; (void)d; (void)name; (void)len; (void)sec; (void)ns; (void)owner; *out=71; snapshot_calls++; return restore_result; }
int32_t afsplus_aros_snapshot_restore_tree(struct AfsplusAros *f, uint64_t r, uint64_t s, uint64_t d, const uint8_t *name, uint32_t len, uint32_t nodes, uint32_t depth, uint32_t metadata, int64_t sec, uint32_t ns, uint64_t owner, uint64_t *out)
{ assert(nodes==4096 && depth==64 && metadata==4194304); return afsplus_aros_snapshot_restore_file(f,r,s,d,name,len,sec,ns,owner,out); }
int32_t afsplus_aros_restore_reclaim(struct AfsplusAros *f, uint64_t scope,
    struct AfsplusArosRestoreRecovery *report, int64_t seconds, uint32_t nanos)
{
    (void)f; (void)seconds; (void)nanos;
    assert(scope != 0 && report->struct_size == sizeof(*report));
    report->flags=AFSPLUS_RESTORE_RECOVERY_DONE;
    report->scanned=1; report->removed=1; snapshot_calls++;
    return 0;
}
/* The object key of a FileInfoBlock, read where the handler writes it:
 * 16 bytes into the extension area that starts at fib_Size64. */
static uint64_t fib_object_key(const struct FileInfoBlock *fib)
{
    uint64_t key;

    memcpy(&key, (const uint8_t *)&fib->fib_Size64 + 16, sizeof(key));
    return key;
}

static uint32_t count_events(char operation)
{
    uint32_t count = 0;
    size_t index;

    for (index = 0; index < event_count; index++)
        count += events[index].operation == operation;
    return count;
}

/* dos/dos64.h: the object key of the 64-bit examine, the positional
 * transfers and the examine by name. */
static void dos64_packets(struct AfsplusArosPacketConfig config,
    uint32_t whole_paths)
{
    enum { READ_AT64 = 2021, WRITE_AT64 = 2022, EXAMINE_NAME64 = 2023 };
    static const uint64_t key = UINT64_C(0x0102030405060708);
    struct AfsplusArosPacketContext *context = NULL;
    struct DosPacket packet;
    struct FileHandle public_file;
    struct FileHandle read_only;
    struct FileInfoBlock fib;
    struct FileInfoBlock64 fib64;
    uint8_t data[8];
    int64_t at;
    BPTR root;
    BPTR lock;
    size_t index;
    uint64_t original_groups = stub_groups;

    /* With the path group the library resolves a whole path in one call;
     * without it the packet layer walks it, a lock a component. */
    stub_groups = whole_paths ? stub_groups | AFSPLUS_AROS_GROUP_PATHS
        : stub_groups & ~AFSPLUS_AROS_GROUP_PATHS;
    assert(afsplus_aros_packet_create(&config, &context) == 0);
    initialize_packet(&packet, ACTION_LOCATE_OBJECT);
    packet.dp_Arg2 = packet_bstr("");
    packet.dp_Arg3 = SHARED_LOCK;
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    root = (BPTR)packet.dp_Res1;
    assert(root != BNULL);
    memset(&public_file, 0, sizeof(public_file));
    initialize_packet(&packet, ACTION_FINDINPUT);
    packet.dp_Arg1 = (SIPTR)MKBADDR(&public_file);
    packet.dp_Arg2 = (SIPTR)root;
    packet.dp_Arg3 = packet_bstr("file");
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE && public_file.fh_Arg1 != 0);

    /* 1. A 64-bit examine of an object with an identity names it and says
     * so; every 64-bit examine packet does. */
    stub_info_object_id = key;
    {
        static const LONG wide[] = { ACTION_EXAMINE_OBJECT64,
            ACTION_EXAMINE_NEXT64, ACTION_EXAMINE_FH64 };
        static const LONG narrow[] = { ACTION_EXAMINE_OBJECT,
            ACTION_EXAMINE_NEXT, ACTION_EXAMINE_FH };

        for (index = 0; index < sizeof(wide) / sizeof(wide[0]); index++)
        {
            memset(&fib64, 0x7b, sizeof(fib64));
            initialize_packet(&packet, wide[index]);
            packet.dp_Arg1 = wide[index] == ACTION_EXAMINE_FH64
                ? public_file.fh_Arg1 : (SIPTR)root;
            packet.dp_Arg2 = (SIPTR)MKBADDR(&fib64);
            assert(afsplus_aros_packet_process(context, &packet) == 0);
            assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
            assert((fib64.fib_ActExtFlags & 2) != 0);
            assert(fib64.fib_ActExtFlags == 2);
            assert(fib_object_key((struct FileInfoBlock *)&fib64) == key);
            /* The scan position stays what it was: not the identity. */
            assert(fib64.fib_DiskKey == (IPTR)UINT32_C(0x12345678));
        }
        /* A 32-bit examine sets neither the flag nor the key. */
        for (index = 0; index < sizeof(narrow) / sizeof(narrow[0]); index++)
        {
            memset(&fib, 0x7b, sizeof(fib));
            initialize_packet(&packet, narrow[index]);
            packet.dp_Arg1 = narrow[index] == ACTION_EXAMINE_FH
                ? public_file.fh_Arg1 : (SIPTR)root;
            packet.dp_Arg2 = (SIPTR)MKBADDR(&fib);
            assert(afsplus_aros_packet_process(context, &packet) == 0);
            assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
            assert(fib.fib_ActExtFlags == 0);
            assert(fib_object_key(&fib) == 0);
        }
        /* An object without an identity: a 64-bit examine sets neither. */
        stub_info_object_id = 0;
        memset(&fib64, 0x7b, sizeof(fib64));
        initialize_packet(&packet, ACTION_EXAMINE_OBJECT64);
        packet.dp_Arg1 = (SIPTR)root;
        packet.dp_Arg2 = (SIPTR)MKBADDR(&fib64);
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE);
        assert(fib64.fib_ActExtFlags == 0);
        assert(fib_object_key((struct FileInfoBlock *)&fib64) == 0);
        stub_info_object_id = key;
    }

    /* 2. ACTION_READ_AT64 and ACTION_WRITE_AT64 transfer at *dp_Arg4 and
     * leave the handle's position where it was. */
    ext_error = 0;
    file_position = 3;
    file_size = 5;
    reset_events();
    memset(data, 0, sizeof(data));
    at = 7;
    initialize_packet(&packet, READ_AT64);
    packet.dp_Arg1 = public_file.fh_Arg1;
    packet.dp_Arg2 = (SIPTR)data;
    packet.dp_Arg3 = 5;
    packet.dp_Arg4 = (SIPTR)&at;
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == 2 && packet.dp_Res2 == 0);
    assert(data[0] == 'o' && data[1] == 'k');
    assert(event_count == 1 && events[0].operation == '2');
    assert(ext_seen[0] == 7 && ext_seen[1] == 5);
    assert(file_position == 3 && at == 7);

    reset_events();
    at = INT64_C(8589934592) + 9;
    initialize_packet(&packet, WRITE_AT64);
    packet.dp_Arg1 = public_file.fh_Arg1;
    packet.dp_Arg2 = (SIPTR)data;
    packet.dp_Arg3 = 4;
    packet.dp_Arg4 = (SIPTR)&at;
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == 4 && packet.dp_Res2 == 0);
    assert(event_count == 1 && events[0].operation == '3');
    assert(ext_seen[0] == UINT64_C(8589934601) && ext_seen[1] == 4);
    assert(file_position == 3 && file_size == 5);

    /* Nothing to transfer needs no buffer, and still asks the library. */
    reset_events();
    at = 0;
    initialize_packet(&packet, READ_AT64);
    packet.dp_Arg1 = public_file.fh_Arg1;
    packet.dp_Arg4 = (SIPTR)&at;
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == 0 && packet.dp_Res2 == 0);
    assert(event_count == 1 && file_position == 3);

    /* The library's own refusal is the packet's, with the DOS failure
     * value of a transfer. */
    reset_events();
    ext_error = ERROR_SEEK_ERROR;
    initialize_packet(&packet, READ_AT64);
    packet.dp_Arg1 = public_file.fh_Arg1;
    packet.dp_Arg2 = (SIPTR)data;
    packet.dp_Arg3 = 5;
    packet.dp_Arg4 = (SIPTR)&at;
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == -1 && packet.dp_Res2 == ERROR_SEEK_ERROR);
    ext_error = 0;

    /* Arguments no transfer can have are refused before the library. */
    {
        static const LONG actions[] = { READ_AT64, WRITE_AT64 };
        int64_t negative = -1;
        size_t fault;

        for (index = 0; index < 2; index++)
        {
            for (fault = 0; fault < 6; fault++)
            {
                reset_events();
                at = 1;
                initialize_packet(&packet, actions[index]);
                packet.dp_Arg1 = public_file.fh_Arg1;
                packet.dp_Arg2 = (SIPTR)data;
                packet.dp_Arg3 = 4;
                packet.dp_Arg4 = (SIPTR)&at;
                switch (fault)
                {
                case 0: packet.dp_Arg4 = 0; break;
                case 1: packet.dp_Arg4 = (SIPTR)&negative; break;
                case 2: packet.dp_Arg3 = -1; break;
                case 3: packet.dp_Arg3 = (SIPTR)UINT64_C(0x100000000); break;
                case 4: packet.dp_Arg2 = 0; break;
                default: packet.dp_Arg1 = 0; break;
                }
                assert(afsplus_aros_packet_process(context, &packet) == 0);
                assert(packet.dp_Res1 == -1);
                assert(packet.dp_Res2 == (fault == 5
                    ? ERROR_INVALID_LOCK : ERROR_BAD_NUMBER));
                assert(event_count == 0);
                assert(file_position == 3);
            }
        }
    }

    /* A handle that may not write: made from a lock while the volume is
     * write-protected. It reads at a position and refuses to write there. */
    initialize_packet(&packet, ACTION_LOCATE_OBJECT);
    packet.dp_Arg1 = (SIPTR)root;
    packet.dp_Arg2 = packet_bstr("data");
    packet.dp_Arg3 = SHARED_LOCK;
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    lock = (BPTR)packet.dp_Res1;
    assert(lock != BNULL);
    stub_disk_readonly = 1;
    memset(&read_only, 0, sizeof(read_only));
    initialize_packet(&packet, ACTION_FH_FROM_LOCK);
    packet.dp_Arg1 = (SIPTR)MKBADDR(&read_only);
    packet.dp_Arg2 = (SIPTR)lock;
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE && read_only.fh_Arg1 != 0);
    stub_disk_readonly = 0;
    reset_events();
    at = 2;
    initialize_packet(&packet, WRITE_AT64);
    packet.dp_Arg1 = read_only.fh_Arg1;
    packet.dp_Arg2 = (SIPTR)data;
    packet.dp_Arg3 = 4;
    packet.dp_Arg4 = (SIPTR)&at;
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == -1
        && packet.dp_Res2 == ERROR_DISK_WRITE_PROTECTED);
    assert(event_count == 0);
    initialize_packet(&packet, READ_AT64);
    packet.dp_Arg1 = read_only.fh_Arg1;
    packet.dp_Arg2 = (SIPTR)data;
    packet.dp_Arg3 = 4;
    packet.dp_Arg4 = (SIPTR)&at;
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == 2 && packet.dp_Res2 == 0);
    assert(event_count == 1 && events[0].operation == '2');

    /* 3. ACTION_EXAMINE_NAME64: the object a path names, described in one
     * packet. The lock made to find it is freed before the reply. */
    reset_events();
    memset(&fib64, 0x7b, sizeof(fib64));
    initialize_packet(&packet, EXAMINE_NAME64);
    packet.dp_Arg1 = (SIPTR)root;
    packet.dp_Arg2 = packet_bstr("dir/leaf");
    packet.dp_Arg3 = (SIPTR)MKBADDR(&fib64);
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
    assert(fib64.fib_FileName[0] == 5);
    assert(memcmp(fib64.fib_FileName + 1, "entry", 5) == 0);
    assert(fib64.fib_Size64 == UINT64_C(0x100000002));
    assert(fib64.fib_NumBlocks64 == UINT64_C(0x100000003));
    assert(fib64.fib_Size == 0 && fib64.fib_NumBlocks == 0);
    assert(fib64.fib_ActExtFlags == 2);
    assert(fib_object_key((struct FileInfoBlock *)&fib64) == key);
    assert(fib64.fib_Comment[0] == 0);
    if (whole_paths)
    {
        assert(event_count == 2);
        assert_event(0, 'A', "dir/leaf", AFSPLUS_AROS_LOCK_SHARED);
    }
    else
    {
        /* One lock for the directory passed through, one for the leaf. */
        assert(event_count == 4);
        assert_event(0, 'L', "dir", AFSPLUS_AROS_LOCK_SHARED);
        assert_event(1, 'L', "leaf", AFSPLUS_AROS_LOCK_SHARED);
    }
    /* The object's own lock is the last one made, and the last one freed. */
    assert(events[event_count - 1].operation == 'F'
        && events[event_count - 1].base == next_lock - 1);
    assert(count_events('A') + count_events('L') == count_events('F'));

    /* A name nothing has: the library's error, no lock made, none freed.
     * The stub refuses only whole paths. */
    if (whole_paths)
    {
        reset_events();
        stub_locate_path_error = ERROR_OBJECT_NOT_FOUND;
        memset(&fib64, 0x7b, sizeof(fib64));
        initialize_packet(&packet, EXAMINE_NAME64);
        packet.dp_Arg1 = (SIPTR)root;
        packet.dp_Arg2 = packet_bstr("gone");
        packet.dp_Arg3 = (SIPTR)MKBADDR(&fib64);
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSFALSE
            && packet.dp_Res2 == ERROR_OBJECT_NOT_FOUND);
        assert(event_count == 1 && events[0].operation == 'A');
        assert(count_events('F') == 0);
        stub_locate_path_error = 0;
    }

    /* The examine fails after the object was found: its lock is freed. */
    reset_events();
    stub_examine_error = ERROR_SEEK_ERROR;
    initialize_packet(&packet, EXAMINE_NAME64);
    packet.dp_Arg1 = (SIPTR)root;
    packet.dp_Arg2 = packet_bstr("dir/leaf");
    packet.dp_Arg3 = (SIPTR)MKBADDR(&fib64);
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSFALSE && packet.dp_Res2 == ERROR_SEEK_ERROR);
    assert(events[event_count - 1].operation == 'F'
        && events[event_count - 1].base == next_lock - 1);
    assert(count_events('A') + count_events('L') == count_events('F'));
    stub_examine_error = 0;

    /* No block to fill: refused before anything is looked up. */
    reset_events();
    initialize_packet(&packet, EXAMINE_NAME64);
    packet.dp_Arg1 = (SIPTR)root;
    packet.dp_Arg2 = packet_bstr("dir/leaf");
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSFALSE
        && packet.dp_Res2 == ERROR_INVALID_LOCK);
    assert(event_count == 0);

    /* A base that is no lock of this handler: refused the same way. */
    reset_events();
    initialize_packet(&packet, EXAMINE_NAME64);
    packet.dp_Arg1 = (SIPTR)MKBADDR(&fib);
    packet.dp_Arg2 = packet_bstr("dir/leaf");
    packet.dp_Arg3 = (SIPTR)MKBADDR(&fib64);
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSFALSE && packet.dp_Res2 != 0);
    assert(event_count == 0);

    /* Across all of it, every lock the packet made was freed. */
    reset_events();
    for (index = 0; index < 5; index++)
    {
        initialize_packet(&packet, EXAMINE_NAME64);
        packet.dp_Arg1 = (SIPTR)root;
        packet.dp_Arg2 = packet_bstr(index % 2 ? "a/b/c" : "d");
        packet.dp_Arg3 = (SIPTR)MKBADDR(&fib64);
        stub_examine_error = index == 3 ? ERROR_SEEK_ERROR : 0;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
    }
    stub_examine_error = 0;
    assert(count_events('A') + count_events('L') >= 5);
    assert(count_events('A') + count_events('L') == count_events('F'));

    stub_info_object_id = 0;
    file_position = 0;
    file_size = 0;
    initialize_packet(&packet, ACTION_END);
    packet.dp_Arg1 = public_file.fh_Arg1;
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    initialize_packet(&packet, ACTION_END);
    packet.dp_Arg1 = read_only.fh_Arg1;
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    initialize_packet(&packet, ACTION_FREE_LOCK);
    packet.dp_Arg1 = (SIPTR)root;
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(afsplus_aros_packet_destroy(context) == 0);
    stub_groups = original_groups;
}

static void snapshot_packets(struct AfsplusArosPacketConfig config)
{
    struct AfsplusArosPacketContext *ctx = NULL;
    struct DosPacket p; struct AfsplusExtRequest r; uint8_t buffer[64];
    uint64_t original_groups = stub_groups;
    stub_groups |= AFSPLUS_AROS_GROUP_SNAPSHOTS | AFSPLUS_AROS_GROUP_RESTORE_RECOVERY;
    config.authorize_backup = authorize_backup;
    config.format = packet_format;
    assert(afsplus_aros_packet_create(&config, &ctx) == 0);
    memset(&r,0,sizeof(r)); r.magic=AFSPLUS_EXT_MAGIC; r.version=AFSPLUS_EXT_VERSION; r.header_size=sizeof(r);
    initialize_packet(&p,ACTION_AFSPLUS_EXT); p.dp_Arg1=(SIPTR)&r;
    r.operation=AFSPLUS_EXT_SNAPSHOT_CREATE;
    assert(afsplus_aros_packet_process(ctx,&p)==0 && p.dp_Res2==0 && r.output_value==7);
    snapshot_allow=0; r.operation=AFSPLUS_EXT_SNAPSHOT_OPEN; r.object[0]=7;
    { uint32_t before=snapshot_calls; assert(afsplus_aros_packet_process(ctx,&p)==0 && p.dp_Res2==ERROR_READ_PROTECTED); assert(snapshot_calls==before); }
    snapshot_allow=1;
    /* Opened by one task's signal port; another task cannot close it. */
    static struct Task opener_task, other_task;
    static struct MsgPort opener_port, other_port;
    opener_port.mp_Flags=PA_SIGNAL; opener_port.mp_SigTask=&opener_task;
    other_port.mp_Flags=PA_SIGNAL; other_port.mp_SigTask=&other_task;
    p.dp_Port=&opener_port;
    assert(afsplus_aros_packet_process(ctx,&p)==0 && p.dp_Res2==0 && r.output_value==99);
    assert(snapshot_opener==(uint64_t)(uintptr_t)&opener_task);
    { struct DosPacket die; initialize_packet(&die,ACTION_DIE);
      assert(afsplus_aros_packet_process(ctx,&die)==0 && die.dp_Res2==ERROR_OBJECT_IN_USE);
      initialize_packet(&die,ACTION_FORMAT); die.dp_Arg1=packet_bstr("Fresh"); die.dp_Arg2=UINT32_C(0x4146532b);
      assert(afsplus_aros_packet_process(ctx,&die)==0 && die.dp_Res2==ERROR_OBJECT_IN_USE); }
    r.operation=AFSPLUS_EXT_SNAPSHOT_READ; r.offset[0]=99; r.object[0]=3; r.buffer=buffer; r.buffer_size=4;
    assert(afsplus_aros_packet_process(ctx,&p)==0 && p.dp_Res2==0 && r.output_count==4 && memcmp(buffer,"boot",4)==0);
    /* Another admitted task cannot read through the opener's reader. */
    p.dp_Port=&other_port;
    assert(afsplus_aros_packet_process(ctx,&p)==0 && p.dp_Res2==ERROR_INVALID_LOCK);
    p.dp_Port=&opener_port;
    /* A missing buffer is a bad request, not a bad name. */
    r.buffer=NULL;
    assert(afsplus_aros_packet_process(ctx,&p)==0 && p.dp_Res2==ERROR_BAD_NUMBER);
    r.buffer=buffer;
    snapshot_allow=0; memset(buffer,0xcc,sizeof(buffer));
    assert(afsplus_aros_packet_process(ctx,&p)==0 && p.dp_Res2==ERROR_READ_PROTECTED && buffer[0]==0xcc);
    r.operation=AFSPLUS_EXT_SNAPSHOT_CLOSE;
    p.dp_Port=&other_port;
    assert(afsplus_aros_packet_process(ctx,&p)==0 && p.dp_Res2==ERROR_INVALID_LOCK);
    /* The opener closes without authority, as after a revocation. */
    p.dp_Port=&opener_port;
    assert(afsplus_aros_packet_process(ctx,&p)==0 && p.dp_Res2==0);
    p.dp_Port=NULL;
    snapshot_allow=1; r.operation=AFSPLUS_EXT_SNAPSHOT_LIST; r.offset[0]=0; r.length=1; r.buffer_size=sizeof(buffer);
    assert(afsplus_aros_packet_process(ctx,&p)==0 && p.dp_Res2==0 && r.output_count==1);
    r.operation=AFSPLUS_EXT_SNAPSHOT_DELETE; r.object[0]=7;
    assert(afsplus_aros_packet_process(ctx,&p)==0 && p.dp_Res2==0);
    r.operation=AFSPLUS_EXT_SNAPSHOT_RESTORE_FILE;
    { uint32_t before=snapshot_calls;
      assert(afsplus_aros_packet_process(ctx,&p)==0 && p.dp_Res2==ERROR_READ_PROTECTED);
      assert(snapshot_calls==before); }
    r.operation=AFSPLUS_EXT_SNAPSHOT_RESTORE_TREE;
    { uint32_t before=snapshot_calls;
      assert(afsplus_aros_packet_process(ctx,&p)==0 && p.dp_Res2==ERROR_READ_PROTECTED);
      assert(snapshot_calls==before); }
    assert(afsplus_aros_packet_destroy(ctx)==0);
    config.authorize_restore=authorize_restore;
    assert(afsplus_aros_packet_create(&config,&ctx)==0);
    { struct DosPacket locate; BPTR destination;
      initialize_packet(&locate,ACTION_LOCATE_OBJECT);
      locate.dp_Arg2=packet_bstr(""); locate.dp_Arg3=SHARED_LOCK;
      assert(afsplus_aros_packet_process(ctx,&locate)==0 && locate.dp_Res2==0);
      destination=(BPTR)locate.dp_Res1;
      r.offset[0]=99; r.object[0]=1; r.object[1]=(uint64_t)(uintptr_t)destination;
      r.name0=(const uint8_t *)"restored"; r.name_length[0]=8;
      r.buffer=NULL; r.buffer_size=4194304; r.length=4096; r.offset[1]=64;
      /* Both authorities are independent and checked before any restore call. */
      for (uint32_t op=AFSPLUS_EXT_SNAPSHOT_RESTORE_FILE;
           op<=AFSPLUS_EXT_SNAPSHOT_RESTORE_TREE; ++op) {
        r.operation=op;
        for (uint32_t backup=0; backup<=1; ++backup) {
          for (uint32_t restore=0; restore<=1; ++restore) {
            uint32_t before=snapshot_calls;
            snapshot_allow=backup; restore_allow=restore;
            assert(afsplus_aros_packet_process(ctx,&p)==0);
            assert(p.dp_Res2 == ((backup && restore) ? 0 : ERROR_READ_PROTECTED));
            assert(snapshot_calls == before + ((backup && restore) ? 1 : 0));
          }
        }
      }
      snapshot_allow=1; restore_allow=1;
      r.operation=AFSPLUS_EXT_SNAPSHOT_RESTORE_TREE;
      assert(afsplus_aros_packet_process(ctx,&p)==0 && p.dp_Res2==0 && r.output_value==71);
      restore_result=AFSPLUS_ERROR_PUBLICATION_UNCERTAIN;
      assert(afsplus_aros_packet_process(ctx,&p)==0 && p.dp_Res2==AFSPLUS_ERROR_PUBLICATION_UNCERTAIN);
      restore_result=0;
      {
        struct AfsplusArosRestoreRecovery recovery;
        memset(&recovery,0,sizeof(recovery)); recovery.struct_size=sizeof(recovery);
        recovery.scan_entries=64; recovery.work_steps=8; recovery.max_depth=64;
        r.operation=AFSPLUS_EXT_RESTORE_RECLAIM; r.object[0]=(uint64_t)(uintptr_t)destination;
        r.buffer=(uint8_t *)&recovery; r.buffer_size=sizeof(recovery);
        snapshot_allow=0; restore_allow=0;
        { uint32_t before=snapshot_calls;
          assert(afsplus_aros_packet_process(ctx,&p)==0 && p.dp_Res2==ERROR_READ_PROTECTED);
          assert(snapshot_calls==before); }
        restore_allow=1; /* Reclaim needs RESTORE; it reads no historical data. */
        assert(afsplus_aros_packet_process(ctx,&p)==0 && p.dp_Res2==0);
        assert(recovery.flags==AFSPLUS_RESTORE_RECOVERY_DONE && recovery.removed==1);
        r.buffer_size=sizeof(recovery)-1;
        assert(afsplus_aros_packet_process(ctx,&p)==0 && p.dp_Res2==ERROR_BAD_NUMBER);
        r.buffer_size=sizeof(recovery); r.buffer=(uint8_t *)&recovery+1;
        assert(afsplus_aros_packet_process(ctx,&p)==0 && p.dp_Res2==ERROR_BAD_NUMBER);
        snapshot_allow=1;
      }
      r.operation=AFSPLUS_EXT_SNAPSHOT_RESTORE_TREE;
      r.object[0]=1; r.buffer=NULL; r.buffer_size=4194304;
      r.length=0;
      assert(afsplus_aros_packet_process(ctx,&p)==0 && p.dp_Res2==ERROR_BAD_NUMBER);
      initialize_packet(&locate,ACTION_FREE_LOCK); locate.dp_Arg1=(SIPTR)destination;
      assert(afsplus_aros_packet_process(ctx,&locate)==0 && locate.dp_Res2==0);
    }
    assert(afsplus_aros_packet_destroy(ctx)==0);
    config.authorize_backup=NULL;
    assert(afsplus_aros_packet_create(&config,&ctx)==0);
    r.operation=AFSPLUS_EXT_SNAPSHOT_CREATE;
    assert(afsplus_aros_packet_process(ctx,&p)==0 && p.dp_Res2==ERROR_READ_PROTECTED);
    assert(afsplus_aros_packet_destroy(ctx)==0); stub_groups=original_groups;
}

static void subtree_packets(struct AfsplusArosPacketConfig config)
{
    struct AfsplusArosPacketContext *ctx = NULL;
    struct DosPacket packet;
    struct NotifyRequest request;
    struct NotifySubtreeMessage *event;
    struct NotifyMessage *current;
    uint64_t groups = stub_groups;
    uint64_t first = stub_next_watch;
    unsigned i;

    reset_events();
    delivered_count = 0;
    memset(&request, 0, sizeof(request));
    request.nr_FullName = (STRPTR)"AFS+:project";
    request.nr_Flags = NRF_SUBTREE | NRF_SEND_MESSAGE | NRF_NOTIFY_INITIAL;
    stub_groups |= AFSPLUS_AROS_GROUP_SUBTREE;
    assert(afsplus_aros_packet_create(&config, &ctx) == 0);
    initialize_packet(&packet, ACTION_ADD_NOTIFY);
    packet.dp_Arg1 = (SIPTR)&request;
    assert(afsplus_aros_packet_process(ctx, &packet) == 0);
    assert(packet.dp_Res2 == ERROR_BAD_NUMBER);
    request.nr_Flags |= NRF_WAIT_REPLY;
    fail_notify_reserve = 1;
    assert(afsplus_aros_packet_process(ctx, &packet) == 0);
    assert(packet.dp_Res2 == ERROR_NO_FREE_STORE && stub_next_watch == first);
    assert(!(request.nr_Flags & NRF_SUBTREE_ACTIVE));
    fail_notify_reserve = 0;
    assert(afsplus_aros_packet_process(ctx, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE && (request.nr_Flags & NRF_SUBTREE_ACTIVE));
    assert(delivered_count == 1 && delivered[0] == &request);
    event = (struct NotifySubtreeMessage *)afsplus_aros_packet_notify_take(ctx, &request);
    assert(event && event->nsm_Message.nm_ExecMessage.mn_Length == sizeof(*event));
    assert(event->nsm_Flags == NSMF_RESCAN && event->nsm_Length == 0);
    assert(afsplus_aros_packet_notify_return(ctx, &event->nsm_Message) == 1);
    stub_rescan = 0;
    fail_allocations = 1;
    current = afsplus_aros_packet_notify_take(ctx, &request);
    assert(current == &event->nsm_Message && request.nr_MsgCount == 1);
    assert(event->nsm_Flags == 0 && event->nsm_Length == 5);
    for (i = 0; i < 1000; i++)
        assert(afsplus_aros_packet_notify_take(ctx, &request) == NULL);
    assert(memcmp(event->nsm_Name, "src/x", 6) == 0);
    assert(afsplus_aros_packet_notify_return(ctx, current) == 1);
    assert(delivered_count == 2 && delivered[1] == &request);
    assert(afsplus_aros_packet_notify_take(ctx, &request) == current);
    assert(event->nsm_Flags == NSMF_RESCAN && event->nsm_Length == 0);
    assert(event->nsm_Name[0] == 0 && fail_allocations == 1);
    fail_allocations = 0;

    /* Old message stays readable, even when the same request is recycled. */
    initialize_packet(&packet, ACTION_REMOVE_NOTIFY);
    packet.dp_Arg1 = (SIPTR)&request;
    assert(afsplus_aros_packet_process(ctx, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE && !(request.nr_Flags & NRF_SUBTREE_ACTIVE));
    request.nr_MsgCount = 0;
    initialize_packet(&packet, ACTION_ADD_NOTIFY);
    packet.dp_Arg1 = (SIPTR)&request;
    assert(afsplus_aros_packet_process(ctx, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE);
    current = afsplus_aros_packet_notify_take(ctx, &request);
    assert(current && current != &event->nsm_Message);
    assert(afsplus_aros_packet_notify_return(ctx, &event->nsm_Message) == 0);
    assert(event->nsm_Flags == NSMF_RESCAN && request.nr_MsgCount == 1);
    packet_free(NULL, event, sizeof(*event));
    assert(afsplus_aros_packet_notify_return(ctx, current) == 1);
    assert(request.nr_MsgCount == 0);
    assert(afsplus_aros_packet_destroy(ctx) == 0);
    assert(request.nr_Handler == NULL && !(request.nr_Flags & NRF_SUBTREE_ACTIVE));

    /* Classic WAIT_REPLY retains its layout and also needs no retry allocation. */
    stub_groups = groups & ~AFSPLUS_AROS_GROUP_SUBTREE;
    assert(afsplus_aros_packet_create(&config, &ctx) == 0);
    initialize_packet(&packet, ACTION_ADD_NOTIFY);
    packet.dp_Arg1 = (SIPTR)&request;
    assert(afsplus_aros_packet_process(ctx, &packet) == 0);
    assert(packet.dp_Res2 == ERROR_ACTION_NOT_KNOWN);
    request.nr_Flags = NRF_SEND_MESSAGE | NRF_WAIT_REPLY;
    assert(afsplus_aros_packet_process(ctx, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE);
    delivered_count = 0;
    fail_allocations = 1;
    current = afsplus_aros_packet_notify_take(ctx, &request);
    assert(current && current->nm_ExecMessage.mn_Length == sizeof(*current));
    assert(!afsplus_aros_packet_notify_take(ctx, &request));
    assert(afsplus_aros_packet_notify_return(ctx, current) == 1);
    assert(delivered_count == 1 && delivered[0] == &request);
    assert(afsplus_aros_packet_notify_take(ctx, &request) == current);
    assert(fail_allocations == 1 && request.nr_MsgCount == 1);
    fail_allocations = 0;
    assert(afsplus_aros_packet_destroy(ctx) == 0);
    assert(afsplus_aros_packet_notify_return(NULL, current) == 0);
    packet_free(NULL, current, sizeof(*current));
    stub_groups = groups;
}

int main(void)
{
    struct AfsplusArosPacketConfig config;
    struct AfsplusArosPacketContext *context = NULL;
    struct DosPacket packet;
    struct FileHandle public_file;
    struct FileInfoBlock fib;
    struct FileInfoBlock64 fib64;
    struct InfoData disk;
    struct InfoData64 disk64;
    BPTR root;
    BPTR located;
    BPTR created;
    uint8_t write_data[4] = { 1, 2, 3, 4 };
    uint8_t read_data[5];

    memset(&config, 0, sizeof(config));
    config.abi_version = AFSPLUS_AROS_PACKET_ABI_VERSION;
    config.struct_size = sizeof(config);
    config.filesystem = STUB_FILESYSTEM;
    config.handler_port = (struct MsgPort *)(uintptr_t)UINT32_C(0x2000);
    config.volume_node = MKBADDR((void *)(uintptr_t)UINT32_C(0x3000));
    config.allocate = packet_allocate;
    config.free = packet_free;
    config.now = packet_now;
    config.minutes_west = packet_minutes_west;
    config.notify = packet_notify;
    config.relabel = packet_relabel;
    config.complete = packet_complete;
    config.trace_take = stub_trace_take;
    assert(afsplus_aros_packet_create(&config, &context) == 0);
    assert(context != NULL);

    initialize_packet(&packet, ACTION_LOCATE_OBJECT);
    packet.dp_Arg2 = packet_bstr("");
    packet.dp_Arg3 = SHARED_LOCK;
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res2 == 0 && packet.dp_Res1 != 0);
    root = (BPTR)packet.dp_Res1;

    reset_events();
    initialize_packet(&packet, ACTION_LOCATE_OBJECT);
    packet.dp_Arg1 = (SIPTR)root;
    packet.dp_Arg2 = packet_bstr("AFS+:one//two");
    packet.dp_Arg3 = EXCLUSIVE_LOCK;
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res2 == 0 && packet.dp_Res1 != 0);
    located = (BPTR)packet.dp_Res1;
    assert_event(0, 'L', "one", AFSPLUS_AROS_LOCK_SHARED);
    assert(events[0].base == 0);
    assert(events[1].operation == 'P');
    assert(events[1].access == AFSPLUS_AROS_LOCK_SHARED);
    assert(events[2].operation == 'F');
    assert_event(3, 'L', "two", AFSPLUS_AROS_LOCK_EXCLUSIVE);
    assert(events[4].operation == 'F');

    reset_events();
    fail_allocations = 1;
    memset(&public_file, 0, sizeof(public_file));
    initialize_packet(&packet, ACTION_FINDOUTPUT);
    packet.dp_Arg1 = (SIPTR)MKBADDR(&public_file);
    packet.dp_Arg2 = (SIPTR)root;
    packet.dp_Arg3 = packet_bstr("must-not-exist");
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSFALSE && packet.dp_Res2 == ERROR_NO_FREE_STORE);
    assert(event_count == 0);

    fail_allocations = 1;
    initialize_packet(&packet, ACTION_CREATE_DIR);
    packet.dp_Arg1 = (SIPTR)root;
    packet.dp_Arg2 = packet_bstr("must-not-be-created");
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSFALSE && packet.dp_Res2 == ERROR_NO_FREE_STORE);
    assert(event_count == 0);

    reset_events();
    initialize_packet(&packet, ACTION_CREATE_DIR);
    packet.dp_Arg1 = (SIPTR)root;
    packet.dp_Arg2 = packet_bstr("parent/newdir");
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 != 0 && packet.dp_Res2 == 0);
    created = (BPTR)packet.dp_Res1;
    assert_event(0, 'L', "parent", AFSPLUS_AROS_LOCK_SHARED);
    assert_event(1, 'C', "newdir", 0);
    assert(events[2].operation == 'F');

    reset_events();
    initialize_packet(&packet, ACTION_RENAME_OBJECT);
    packet.dp_Arg1 = (SIPTR)root;
    packet.dp_Arg2 = packet_bstr("old");
    packet.dp_Arg3 = (SIPTR)root;
    packet.dp_Arg4 = packet_bstr("parent/new");
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
    assert_event(0, 'L', "parent", AFSPLUS_AROS_LOCK_SHARED);
    assert_event(1, 'R', "old", 0);
    assert_event(2, 'r', "new", 0);
    assert(events[3].operation == 'F');

    reset_events();
    initialize_packet(&packet, AFSPLUS_ACTION_REPLACE_OBJECT);
    packet.dp_Arg1 = (SIPTR)root;
    packet.dp_Arg2 = packet_bstr("old");
    packet.dp_Arg3 = (SIPTR)root;
    packet.dp_Arg4 = packet_bstr("parent/new");
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
    assert_event(0, 'L', "parent", AFSPLUS_AROS_LOCK_SHARED);
    assert_event(1, '7', "old", 0);
    assert(ext_seen[4]);

    /* Every refusal of the replacement contract reaches the sender as the
     * entry point states it, with DOSFALSE. The same object under both names
     * is the entry point's success and travels as one. */
    {
        static const int32_t refusals[] = {
            ERROR_OBJECT_WRONG_TYPE, ERROR_OBJECT_IN_USE,
            ERROR_DELETE_PROTECTED, ERROR_DISK_WRITE_PROTECTED,
            ERROR_OBJECT_NOT_FOUND,
        };
        unsigned int index;

        for (index = 0; index < sizeof(refusals) / sizeof(refusals[0]);
            index++)
        {
            reset_events();
            ext_error = refusals[index];
            initialize_packet(&packet, AFSPLUS_ACTION_REPLACE_OBJECT);
            packet.dp_Arg1 = (SIPTR)root;
            packet.dp_Arg2 = packet_bstr("old");
            packet.dp_Arg3 = (SIPTR)root;
            packet.dp_Arg4 = packet_bstr("new");
            assert(afsplus_aros_packet_process(context, &packet) == 0);
            assert(packet.dp_Res1 == DOSFALSE
                && packet.dp_Res2 == refusals[index]);
            assert_event(0, '7', "old", 0);
            assert(event_count == 1);
        }
        ext_error = 0;

        reset_events();
        initialize_packet(&packet, AFSPLUS_ACTION_REPLACE_OBJECT);
        packet.dp_Arg1 = (SIPTR)root;
        packet.dp_Arg2 = packet_bstr("new");
        packet.dp_Arg3 = (SIPTR)root;
        packet.dp_Arg4 = packet_bstr("new");
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
        assert_event(0, '7', "new", 0);
        assert(ext_seen[4] && event_count == 1);
    }

    /* A library without the API v2 group does not know the action. It says
     * so whatever the arguments are, here two locks it never issued, and
     * reaches no entry point. The classic rename keeps working. */
    {
        struct AfsplusArosPacketContext *plain = NULL;
        uint64_t all_groups = stub_groups;

        stub_groups &= ~AFSPLUS_AROS_GROUP_API_V2;
        assert(afsplus_aros_packet_create(&config, &plain) == 0);
        reset_events();
        initialize_packet(&packet, AFSPLUS_ACTION_REPLACE_OBJECT);
        packet.dp_Arg1 = (SIPTR)MKBADDR((void *)(uintptr_t)UINT32_C(0x7000));
        packet.dp_Arg2 = packet_bstr("old");
        packet.dp_Arg3 = (SIPTR)MKBADDR((void *)(uintptr_t)UINT32_C(0x7000));
        packet.dp_Arg4 = packet_bstr("new");
        assert(afsplus_aros_packet_process(plain, &packet) == 0);
        assert(packet.dp_Res1 == DOSFALSE
            && packet.dp_Res2 == ERROR_ACTION_NOT_KNOWN);
        assert(event_count == 0);
        initialize_packet(&packet, ACTION_RENAME_OBJECT);
        packet.dp_Arg2 = packet_bstr("old");
        packet.dp_Arg4 = packet_bstr("new");
        assert(afsplus_aros_packet_process(plain, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
        assert(afsplus_aros_packet_destroy(plain) == 0);
        stub_groups = all_groups;
    }

    reset_events();
    initialize_packet(&packet, ACTION_MAKE_LINK);
    packet.dp_Arg1 = (SIPTR)root;
    packet.dp_Arg2 = packet_bstr("links/copy");
    packet.dp_Arg3 = (SIPTR)created;
    packet.dp_Arg4 = LINK_HARD;
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
    assert_event(0, 'L', "links", AFSPLUS_AROS_LOCK_SHARED);
    assert_event(1, 'H', "copy", (uint32_t)created_lock_id);
    assert(events[2].operation == 'F');

    reset_events();
    initialize_packet(&packet, ACTION_DELETE_OBJECT);
    packet.dp_Arg1 = (SIPTR)root;
    packet.dp_Arg2 = packet_bstr("trash/dead");
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
    assert_event(0, 'L', "trash", AFSPLUS_AROS_LOCK_SHARED);
    assert_event(1, 'X', "dead", 0);
    assert(events[2].operation == 'F');

    reset_events();
    memset(&public_file, 0, sizeof(public_file));
    initialize_packet(&packet, ACTION_FINDOUTPUT);
    packet.dp_Arg1 = (SIPTR)MKBADDR(&public_file);
    packet.dp_Arg2 = (SIPTR)root;
    packet.dp_Arg3 = packet_bstr("dir/file");
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
    assert(public_file.fh_Arg1 != 0);
    assert_event(0, 'L', "dir", AFSPLUS_AROS_LOCK_SHARED);
    assert_event(1, 'O', "file", AFSPLUS_AROS_OPEN_NEW_FILE);
    assert(events[2].operation == 'F');

    initialize_packet(&packet, ACTION_EXAMINE_FH);
    packet.dp_Arg1 = public_file.fh_Arg1;
    packet.dp_Arg2 = 0;
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSFALSE && packet.dp_Res2 == ERROR_INVALID_LOCK);
    assert(examine_count == 0);

    initialize_packet(&packet, ACTION_WRITE);
    packet.dp_Arg1 = public_file.fh_Arg1;
    packet.dp_Arg2 = (SIPTR)write_data;
    packet.dp_Arg3 = sizeof(write_data);
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == (SIPTR)sizeof(write_data));

    /* MorphOS pointer packets: addresses must never become offsets. */
    {
        QUAD position = INT64_C(8589934592), old = -77;
        QUAD size = INT64_C(4294967301), actual = -88;
        initialize_packet(&packet, ACTION_SEEK64);
        packet.dp_Arg1 = public_file.fh_Arg1;
        packet.dp_Arg2 = (SIPTR)&position;
        packet.dp_Arg3 = OFFSET_BEGINNING;
        packet.dp_Arg4 = (SIPTR)&old;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
        assert(old == 4 && position == INT64_C(8589934592));
        assert(file_position == UINT64_C(8589934592));

        initialize_packet(&packet, ACTION_SET_FILE_SIZE64);
        packet.dp_Arg1 = public_file.fh_Arg1;
        packet.dp_Arg2 = (SIPTR)&size;
        packet.dp_Arg3 = OFFSET_BEGINNING;
        packet.dp_Arg4 = (SIPTR)&actual;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
        assert(actual == INT64_C(4294967301) && size == actual);
        assert(file_size == UINT64_C(4294967301));

        /* NULL input/output fails before any state change, leaving outputs. */
        {
            LONG actions[] = { ACTION_SEEK64, ACTION_SET_FILE_SIZE64 };
            size_t i;
            for (i = 0; i < sizeof(actions)/sizeof(actions[0]); i++)
            {
                initialize_packet(&packet, actions[i]);
                packet.dp_Arg1 = public_file.fh_Arg1;
                packet.dp_Arg3 = OFFSET_BEGINNING;
                actual = -99;
                packet.dp_Arg4 = (SIPTR)&actual;
                assert(afsplus_aros_packet_process(context, &packet) == 0);
                assert(packet.dp_Res1 == DOSFALSE && packet.dp_Res2 == ERROR_BAD_NUMBER);
                assert(actual == -99);
                packet.dp_Arg2 = (SIPTR)&position;
                packet.dp_Arg4 = 0;
                assert(afsplus_aros_packet_process(context, &packet) == 0);
                assert(packet.dp_Res1 == DOSFALSE && packet.dp_Res2 == ERROR_BAD_NUMBER);
                assert(file_position == UINT64_C(8589934592));
                assert(file_size == UINT64_C(4294967301));
            }
        }
        /* A two-byte-aligned argument is valid on MorphOS 32-bit ABIs.
         * Input and output can also alias: read before publishing a result. */
        {
            uint8_t bytes[18];
            QUAD observed;
            position = -1;
            memcpy(bytes + 2, &position, sizeof(position));
            packet.dp_Type = ACTION_SEEK64;
            packet.dp_Arg2 = (SIPTR)(bytes + 2);
            packet.dp_Arg3 = OFFSET_CURRENT;
            packet.dp_Arg4 = (SIPTR)(bytes + 2);
            assert(afsplus_aros_packet_process(context, &packet) == 0);
            memcpy(&observed, bytes + 2, sizeof(observed));
            assert(packet.dp_Res1 == DOSTRUE && observed == INT64_C(8589934592));
            assert(file_position == UINT64_C(8589934591));
        }
#if (__WORDSIZE == 64)
        /* OS4 actions still carry values directly on 64-bit targets. */
        initialize_packet(&packet, ACTION_CHANGE_FILE_POSITION64);
        packet.dp_Arg1 = public_file.fh_Arg1;
        packet.dp_Arg2 = INT64_C(8589934592);
        packet.dp_Arg3 = OFFSET_BEGINNING;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
        packet.dp_Type = ACTION_GET_FILE_POSITION64;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == INT64_C(8589934592));
        packet.dp_Type = ACTION_CHANGE_FILE_SIZE64;
        packet.dp_Arg2 = INT64_C(4294967301);
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
        packet.dp_Type = ACTION_GET_FILE_SIZE64;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == INT64_C(4294967301));
#endif
        position = 0;
        initialize_packet(&packet, ACTION_SEEK64);
        packet.dp_Arg1 = public_file.fh_Arg1;
        packet.dp_Arg2 = (SIPTR)&position;
        packet.dp_Arg3 = OFFSET_BEGINNING;
        packet.dp_Arg4 = (SIPTR)&old;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
        assert(old == INT64_C(8589934592) && file_position == 0);
    }
    memset(read_data, 0, sizeof(read_data));
    initialize_packet(&packet, ACTION_READ);
    packet.dp_Arg1 = public_file.fh_Arg1;
    packet.dp_Arg2 = (SIPTR)read_data;
    packet.dp_Arg3 = sizeof(read_data);
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == (SIPTR)sizeof(read_data) && packet.dp_Res2 == 0);
    assert(memcmp(read_data, "hello", sizeof(read_data)) == 0);

    memset(&fib, 0, sizeof(fib));
    initialize_packet(&packet, ACTION_EXAMINE_FH);
    packet.dp_Arg1 = public_file.fh_Arg1;
    packet.dp_Arg2 = (SIPTR)MKBADDR(&fib);
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
    assert(fib.fib_FileName[0] == 5);
    assert(memcmp(fib.fib_FileName + 1, "entry", 5) == 0);
    assert(fib.fib_Size == INT32_MAX);
    assert(fib.fib_Date.ds_Days == 1);
    assert(fib.fib_Date.ds_Minute == 1);
    assert(fib.fib_Date.ds_Tick == 52);

    memset(&fib64, 0, sizeof(fib64));
    initialize_packet(&packet, ACTION_EXAMINE_FH64);
    packet.dp_Arg1 = public_file.fh_Arg1;
    packet.dp_Arg2 = (SIPTR)MKBADDR(&fib64);
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
    assert(fib64.fib_Size64 == UINT64_C(0x100000002));
    assert(fib64.fib_NumBlocks64 == UINT64_C(0x100000003));
    assert(fib64.fib_Size == 0 && fib64.fib_NumBlocks == 0);
    assert(fib64.fib_ActExtFlags == 0);
    assert(fib64.fib_OwnerUID == 501 && fib64.fib_OwnerGID == 0);

    /* 31-bit compatibility boundary, all three explicit examine packets. */
    {
        uint64_t values[] = { INT32_MAX, UINT64_C(2147483648), UINT64_C(4294967297) };
        LONG actions[] = { ACTION_EXAMINE_OBJECT64, ACTION_EXAMINE_NEXT64, ACTION_EXAMINE_FH64 };
        size_t i, j;
        for (i = 0; i < sizeof(values)/sizeof(values[0]); i++)
        {
            stub_info_size = stub_info_blocks = values[i];
            for (j = 0; j < sizeof(actions)/sizeof(actions[0]); j++)
            {
                memset(&fib64, 0x7b, sizeof(fib64));
                fib64.fib_ReqExtFlags = 0;
                initialize_packet(&packet, actions[j]);
                packet.dp_Arg1 = actions[j] == ACTION_EXAMINE_FH64
                    ? public_file.fh_Arg1 : (SIPTR)root;
                packet.dp_Arg2 = (SIPTR)MKBADDR(&fib64);
                assert(afsplus_aros_packet_process(context, &packet) == 0);
                assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
                assert(fib64.fib_Size64 == values[i] && fib64.fib_NumBlocks64 == values[i]);
                assert(fib64.fib_Size == (i == 0 ? INT32_MAX : 0));
                assert(fib64.fib_NumBlocks == (i == 0 ? INT32_MAX : 0));
                assert(fib64.fib_ActExtFlags == 0);
            }
            initialize_packet(&packet, ACTION_EXAMINE_FH);
            packet.dp_Arg1 = public_file.fh_Arg1;
            packet.dp_Arg2 = (SIPTR)MKBADDR(&fib);
            assert(afsplus_aros_packet_process(context, &packet) == 0);
            assert(packet.dp_Res1 == DOSTRUE && fib.fib_Size == INT32_MAX && fib.fib_NumBlocks == INT32_MAX);
        }
        stub_info_size = UINT64_C(0x100000002);
        stub_info_blocks = UINT64_C(0x100000003);
    }

    memset(&disk, 0, sizeof(disk));
    initialize_packet(&packet, ACTION_DISK_INFO);
    packet.dp_Arg1 = (SIPTR)MKBADDR(&disk);
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
    assert(disk.id_NumBlocks == INT32_MAX);
    assert(disk.id_BytesPerBlock == 4096);

    memset(&disk64, 0, sizeof(disk64));
    initialize_packet(&packet, ACTION_INFO64);
    packet.dp_Arg2 = (SIPTR)MKBADDR(&disk64);
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
    assert(disk64.id_NumBlocks64 == UINT64_C(0x100000005));
    assert(disk64.id_NumBlocksUsed64 == UINT64_C(0x100000004));
    assert(disk64.id_NumBlocks == INT32_MAX && disk64.id_NumBlocksUsed == INT32_MAX);

    /* 2020 also names a proposed console packet. A live file token is
     * never an Info lock. Allocate a full block to expose an old overwrite
     * without actually overflowing the small console structure. */
    {
        union { struct InfoData64 align; uint8_t bytes[sizeof(struct InfoData64) + 32]; } arena;
        uint8_t expected[sizeof(arena.bytes)];
        SIPTR extras[] = { 0, 8, 16 };
        size_t i;
        memset(&arena, 0x6b, sizeof(arena));
        memcpy(expected, arena.bytes, sizeof(expected));
        for (i = 0; i < sizeof(extras)/sizeof(extras[0]); i++)
        {
            initialize_packet(&packet, ACTION_INFO64);
            packet.dp_Arg1 = public_file.fh_Arg1;
            packet.dp_Arg2 = (SIPTR)arena.bytes; /* Raw console pointer. */
            packet.dp_Arg3 = extras[i];
            assert(afsplus_aros_packet_process(context, &packet) == 0);
            assert(memcmp(expected, arena.bytes, sizeof(expected)) == 0);
            assert(packet.dp_Res1 == DOSFALSE && packet.dp_Res2 == ERROR_ACTION_NOT_KNOWN);
        }
        /* An invalid token must fail before attempting the poison output. */
        packet.dp_Arg1 = (SIPTR)UINT32_C(0x12345);
        packet.dp_Arg2 = 1;
        packet.dp_Arg3 = 0;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSFALSE && packet.dp_Res2 == ERROR_INVALID_LOCK);
        initialize_packet(&packet, ACTION_INFO64);
        packet.dp_Arg1 = (SIPTR)root;
        packet.dp_Arg2 = (SIPTR)MKBADDR(&disk64);
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE && disk64.id_NumBlocks64 == UINT64_C(0x100000005));
    }

    /* A close of a written file closes it and nothing more: ADR-121 does
     * not make Close() a durability point, so the packet layer asks for no
     * commit here. The dismount case below still does. */
    initialize_packet(&packet, ACTION_END);
    packet.dp_Arg1 = public_file.fh_Arg1;
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
    assert(fsync_count == 0 && close_count == 1);

    /* C2: MODE_OLDFILE opens the existing file with a handle that may
     * write, as the Fast File System and SFS let it; the write reaches the
     * library instead of being refused as write-protected here. */
    reset_events();
    memset(&public_file, 0, sizeof(public_file));
    initialize_packet(&packet, ACTION_FINDINPUT);
    packet.dp_Arg1 = (SIPTR)MKBADDR(&public_file);
    packet.dp_Arg2 = (SIPTR)root;
    packet.dp_Arg3 = packet_bstr("dir/file");
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
    assert_event(1, 'O', "file", AFSPLUS_AROS_OPEN_OLD_FILE);
    initialize_packet(&packet, ACTION_WRITE);
    packet.dp_Arg1 = public_file.fh_Arg1;
    packet.dp_Arg2 = (SIPTR)write_data;
    packet.dp_Arg3 = sizeof(write_data);
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == (SIPTR)sizeof(write_data));
    initialize_packet(&packet, ACTION_END);
    packet.dp_Arg1 = public_file.fh_Arg1;
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
    assert(fsync_count == 0 && close_count == 2);

    /* C2: metadata setters resolve a path to parent lock plus leaf. */
    {
        struct DateStamp stamp;

        reset_events();
        initialize_packet(&packet, ACTION_SET_PROTECT);
        packet.dp_Arg2 = (SIPTR)root;
        packet.dp_Arg3 = packet_bstr("dir/note");
        packet.dp_Arg4 = 0x71;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
        assert(stub_protection == 0x71);
        assert_event(0, 'L', "dir", AFSPLUS_AROS_LOCK_SHARED);
        assert_event(1, 'p', "note", 0);

        /* A path without a leaf addresses the resolved lock itself. */
        reset_events();
        initialize_packet(&packet, ACTION_SET_PROTECT);
        packet.dp_Arg2 = (SIPTR)root;
        packet.dp_Arg3 = packet_bstr("dir/");
        packet.dp_Arg4 = 0x0F;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
        assert(stub_protection == 0x0F);
        assert_event(0, 'L', "dir", AFSPLUS_AROS_LOCK_SHARED);
        assert_event(1, 'p', "", 0);

        reset_events();
        initialize_packet(&packet, ACTION_SET_OWNER);
        packet.dp_Arg2 = (SIPTR)root;
        packet.dp_Arg3 = packet_bstr("dir/note");
        packet.dp_Arg4 = (501u << 16) | 20u;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
        assert(stub_owner_uid == 501 && stub_owner_gid == 20);
        assert_event(0, 'L', "dir", AFSPLUS_AROS_LOCK_SHARED);
        assert_event(1, 'u', "note", 0);
        stub_owner_gid = 70000;

        /* 1978-01-02 00:01:01.04: day 1, minute 1, tick 52. */
        stamp.ds_Days = 1;
        stamp.ds_Minute = 1;
        stamp.ds_Tick = 52;
        reset_events();
        initialize_packet(&packet, ACTION_SET_DATE);
        packet.dp_Arg2 = (SIPTR)root;
        packet.dp_Arg3 = packet_bstr("note");
        packet.dp_Arg4 = (SIPTR)&stamp;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
        assert(stub_modified_seconds == INT64_C(252547261));
        assert(stub_modified_nanoseconds == UINT32_C(40000000));
        assert_event(0, 'd', "note", 0);

        /* Read the same UTC instant on both sides of midnight. Feeding each
         * local result back through SetDate must preserve the on-disk time. */
        const int32_t offsets[] = { 300, -330 };
        for (unsigned i = 0; i < sizeof(offsets) / sizeof(offsets[0]); i++) {
            stub_minutes_west = offsets[i];
            initialize_packet(&packet, ACTION_EXAMINE_OBJECT);
            packet.dp_Arg1 = (SIPTR)root;
            packet.dp_Arg2 = (SIPTR)MKBADDR(&fib);
            assert(afsplus_aros_packet_process(context, &packet) == 0);
            assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
            assert(fib.fib_Date.ds_Days == (i == 0 ? 0 : 1));
            assert(fib.fib_Date.ds_Minute == (i == 0 ? 1141 : 331));
            assert(fib.fib_Date.ds_Tick == 52);
            initialize_packet(&packet, ACTION_SET_DATE);
            packet.dp_Arg2 = (SIPTR)root;
            packet.dp_Arg3 = packet_bstr("note");
            packet.dp_Arg4 = (SIPTR)&fib.fib_Date;
            assert(afsplus_aros_packet_process(context, &packet) == 0);
            assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
            assert(stub_modified_seconds == INT64_C(252547261));
            assert(stub_modified_nanoseconds == UINT32_C(40000000));
        }
        stub_minutes_west = 0;

        stamp.ds_Tick = 3000;
        reset_events();
        initialize_packet(&packet, ACTION_SET_DATE);
        packet.dp_Arg2 = (SIPTR)root;
        packet.dp_Arg3 = packet_bstr("note");
        packet.dp_Arg4 = (SIPTR)&stamp;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSFALSE
            && packet.dp_Res2 == ERROR_BAD_NUMBER);
        assert(event_count == 0);
    }

    /* C2: soft links. */
    {
        char resolved[32];

        reset_events();
        initialize_packet(&packet, ACTION_MAKE_LINK);
        packet.dp_Arg1 = (SIPTR)root;
        packet.dp_Arg2 = packet_bstr("dir/alias");
        packet.dp_Arg3 = (SIPTR)"Work:real";
        packet.dp_Arg4 = LINK_SOFT;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
        assert_event(0, 'L', "dir", AFSPLUS_AROS_LOCK_SHARED);
        assert_event(1, 'S', "alias", 0);
        assert_event(2, 's', "Work:real", 0);

        /* A relative target replaces the link component in place. */
        stub_link_target = "real";
        memset(resolved, 0x7e, sizeof(resolved));
        initialize_packet(&packet, ACTION_READ_LINK);
        packet.dp_Arg1 = (SIPTR)root;
        packet.dp_Arg2 = (SIPTR)"dir/link/tail";
        packet.dp_Arg3 = (SIPTR)resolved;
        packet.dp_Arg4 = sizeof(resolved);
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == 13 && packet.dp_Res2 == 0);
        assert(memcmp(resolved, "dir/real/tail\0\x7e", 15) == 0);

        /* A target naming a volume discards the prefix. */
        stub_link_target = "Work:";
        initialize_packet(&packet, ACTION_READ_LINK);
        packet.dp_Arg1 = (SIPTR)root;
        packet.dp_Arg2 = (SIPTR)"dir/link/tail";
        packet.dp_Arg3 = (SIPTR)resolved;
        packet.dp_Arg4 = sizeof(resolved);
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == 9 && packet.dp_Res2 == 0);
        assert(strcmp(resolved, "Work:tail") == 0);

        /* One byte short of "dir/real/tail" plus NUL: -2, never truncation. */
        stub_link_target = "real";
        initialize_packet(&packet, ACTION_READ_LINK);
        packet.dp_Arg1 = (SIPTR)root;
        packet.dp_Arg2 = (SIPTR)"dir/link/tail";
        packet.dp_Arg3 = (SIPTR)resolved;
        packet.dp_Arg4 = 13;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == -2
            && packet.dp_Res2 == ERROR_LINE_TOO_LONG);

        /* A path without any soft link is not a link. */
        initialize_packet(&packet, ACTION_READ_LINK);
        packet.dp_Arg1 = (SIPTR)root;
        packet.dp_Arg2 = (SIPTR)"dir/file";
        packet.dp_Arg3 = (SIPTR)resolved;
        packet.dp_Arg4 = sizeof(resolved);
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == -1
            && packet.dp_Res2 == ERROR_OBJECT_WRONG_TYPE);
    }

    /* C4: the extension packet. */
    {
        struct AfsplusExtRequest request;
        struct FileHandle writable_file;
        struct AfsplusArosCapabilities capabilities;
        struct AfsplusArosExtent extents[3];
        uint8_t data[8];
        uint64_t file_object;
        uint64_t root_id;

        memset(&writable_file, 0, sizeof(writable_file));
        initialize_packet(&packet, ACTION_FINDOUTPUT);
        packet.dp_Arg1 = (SIPTR)MKBADDR(&writable_file);
        packet.dp_Arg2 = (SIPTR)root;
        packet.dp_Arg3 = packet_bstr("ext");
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE);
        file_object = (uint64_t)writable_file.fh_Arg1;

#define EXT_SEND(expected_res1, expected_res2) \
    do { \
        initialize_packet(&packet, ACTION_AFSPLUS_EXT); \
        packet.dp_Arg1 = (SIPTR)&request; \
        reset_events(); \
        assert(afsplus_aros_packet_process(context, &packet) == 0); \
        assert(packet.dp_Res1 == (expected_res1) \
            && packet.dp_Res2 == (expected_res2)); \
    } while (0)
#define EXT_BEGIN(op) \
    do { \
        memset(&request, 0, sizeof(request)); \
        request.magic = AFSPLUS_EXT_MAGIC; \
        request.version = AFSPLUS_EXT_VERSION; \
        request.header_size = sizeof(request); \
        request.operation = (op); \
    } while (0)

        /* The envelope is checked before anything is touched. */
        initialize_packet(&packet, ACTION_AFSPLUS_EXT);
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res2 == ERROR_REQUIRED_ARG_MISSING);
        EXT_BEGIN(AFSPLUS_EXT_INTERFACE);
        request.magic ^= 1;
        request.output_value = 0x7e7e;
        EXT_SEND(DOSFALSE, ERROR_BAD_NUMBER);
        assert(request.output_value == 0x7e7e);
        EXT_BEGIN(AFSPLUS_EXT_INTERFACE);
        request.version = 2;
        EXT_SEND(DOSFALSE, ERROR_BAD_NUMBER);
        EXT_BEGIN(AFSPLUS_EXT_INTERFACE);
        request.header_size = sizeof(request) - 1;
        EXT_SEND(DOSFALSE, ERROR_BAD_NUMBER);
        EXT_BEGIN(99);
        EXT_SEND(DOSFALSE, ERROR_BAD_NUMBER);
        assert(event_count == 0);

        /* A sender that owns only the eight-byte prefix, with a size that
         * says so: nothing behind the prefix is read. The bytes end where an
         * inaccessible page begins. */
        {
            struct AfsplusExtRequest prefix;
            uint8_t *short_block = before_guard_page(AFSPLUS_EXT_PREFIX_BYTES);

            memset(&prefix, 0, sizeof(prefix));
            prefix.magic = AFSPLUS_EXT_MAGIC;
            prefix.version = AFSPLUS_EXT_VERSION;
            prefix.header_size = AFSPLUS_EXT_PREFIX_BYTES;
            memcpy(short_block, &prefix, AFSPLUS_EXT_PREFIX_BYTES);
            initialize_packet(&packet, ACTION_AFSPLUS_EXT);
            packet.dp_Arg1 = (SIPTR)short_block;
            assert(afsplus_aros_packet_process(context, &packet) == 0);
            assert(packet.dp_Res1 == DOSFALSE
                && packet.dp_Res2 == ERROR_BAD_NUMBER);
        }

        /* Bits without a meaning are refused, so they can get one later. */
        EXT_BEGIN(AFSPLUS_EXT_INTERFACE);
        request.reserved = 1;
        EXT_SEND(DOSFALSE, ERROR_BAD_NUMBER);
        EXT_BEGIN(AFSPLUS_EXT_INTERFACE);
        request.flags = 1;
        EXT_SEND(DOSFALSE, ERROR_BAD_NUMBER);

        /* A longer block from a newer client is served by its known part. */
        EXT_BEGIN(AFSPLUS_EXT_INTERFACE);
        request.header_size = sizeof(request) + 16;
        EXT_SEND(DOSTRUE, 0);
        assert(request.output_count == stub_revision);
        assert(request.output_flags == AFSPLUS_AROS_PACKET_ABI_VERSION);
        assert(request.output_value == stub_groups);

        /* A struct buffer must hold the size it declares. */
        memset(&capabilities, 0, sizeof(capabilities));
        capabilities.struct_size = sizeof(capabilities);
        EXT_BEGIN(AFSPLUS_EXT_CAPABILITIES);
        request.buffer = &capabilities;
        request.buffer_size = sizeof(capabilities) - 1;
        EXT_SEND(DOSFALSE, ERROR_BAD_NUMBER);
        assert(event_count == 0);
        request.buffer_size = sizeof(capabilities);
        EXT_SEND(DOSTRUE, 0);
        assert(capabilities.mount_mode == 77);
        assert(ext_seen[0] == sizeof(capabilities));

        /* The declared size is read once. A writer that enlarges it during
         * the call moves nothing: the entry point never sees this buffer,
         * and exactly the size read at entry is copied back. */
        {
            union { uint8_t bytes[96]; struct AfsplusArosCapabilities c; }
                guarded;
            /* A newer client: its struct has sixteen bytes this handler
             * does not know. */
            uint32_t declared = sizeof(struct AfsplusArosCapabilities) + 16;
            size_t at;

            memset(&guarded, 0x7e, sizeof(guarded));
            memcpy(guarded.bytes, &declared, sizeof(declared));
            ext_caller_buffer = guarded.bytes;
            EXT_BEGIN(AFSPLUS_EXT_CAPABILITIES);
            request.buffer = guarded.bytes;
            request.buffer_size = sizeof(guarded);
            EXT_SEND(DOSTRUE, 0);
            ext_caller_buffer = NULL;
            assert(guarded.c.struct_size == sizeof(guarded.c)
                && guarded.c.mount_mode == 77);
            for (at = sizeof(guarded.c); at < sizeof(guarded); at++)
                assert(guarded.bytes[at] == 0x7e);

            /* Below the first published layout the entry point refuses, and
             * the transport hands that answer on with the buffer untouched. */
            declared = AFSPLUS_AROS_CAPABILITIES_FIRST_LAYOUT - 1;
            memset(&guarded, 0x7e, sizeof(guarded));
            memcpy(guarded.bytes, &declared, sizeof(declared));
            EXT_SEND(DOSFALSE, ERROR_BAD_NUMBER);
            for (at = sizeof(declared); at < sizeof(guarded); at++)
                assert(guarded.bytes[at] == 0x7e);
        }

        /* Positioned I/O on the application's fh_Arg1. */
        EXT_BEGIN(AFSPLUS_EXT_READ_AT);
        request.object[0] = file_object;
        request.offset[0] = UINT64_C(0x500000000);
        request.buffer = data;
        request.buffer_size = sizeof(data);
        EXT_SEND(DOSTRUE, 0);
        assert(events[0].operation == '2' && events[0].base >= 100);
        assert(ext_seen[0] == UINT64_C(0x500000000) && ext_seen[1] == 8);
        assert(request.output_count == 2 && data[0] == 'o');
        request.operation = AFSPLUS_EXT_WRITE_AT;
        EXT_SEND(DOSTRUE, 0);
        assert(events[0].operation == '3' && request.output_count == 8);
        /* Not a file of this handler, and a lock is not a file. */
        request.object[0] = (uint64_t)root;
        EXT_SEND(DOSFALSE, ERROR_INVALID_LOCK);
        request.object[0] = file_object;
        request.buffer = NULL;
        EXT_SEND(DOSFALSE, ERROR_BAD_NUMBER);
        assert(event_count == 0);

        /* Locks travel as BPTRs; zero is the root for a base, never for the
         * clone source. */
        initialize_packet(&packet, ACTION_LOCATE_OBJECT);
        packet.dp_Arg1 = (SIPTR)root;
        packet.dp_Arg2 = packet_bstr("");
        packet.dp_Arg3 = SHARED_LOCK;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        EXT_BEGIN(AFSPLUS_EXT_CLONE_FILE);
        request.object[0] = (uint64_t)packet.dp_Res1;
        request.name1 = (const uint8_t *)"copy";
        request.name_length[1] = 4;
        {
            BPTR source = (BPTR)packet.dp_Res1;

            EXT_SEND(DOSTRUE, 0);
            assert_event(0, '4', "copy", 0);
            root_id = events[0].base;
            assert(root_id != 0 && ext_seen[0] == 0);
            request.object[0] = 0;
            EXT_SEND(DOSFALSE, ERROR_INVALID_LOCK);
            request.object[0] = file_object;
            EXT_SEND(DOSFALSE, ERROR_INVALID_LOCK);
            assert(event_count == 0);
            initialize_packet(&packet, ACTION_FREE_LOCK);
            packet.dp_Arg1 = (SIPTR)source;
            assert(afsplus_aros_packet_process(context, &packet) == 0);
        }

        /* A name length is bounded before its bytes are read: the fakes are
         * never reached with a 4 GiB claim, nor with one byte too many. */
        EXT_BEGIN(AFSPLUS_EXT_LOOKUP_ID);
        request.name0 = (const uint8_t *)"x";
        request.name_length[0] = UINT32_MAX;
        EXT_SEND(DOSFALSE, ERROR_INVALID_COMPONENT_NAME);
        assert(event_count == 0);
        request.name_length[0] = AFSPLUS_EXT_NAME_MAX + 1;
        EXT_SEND(DOSFALSE, ERROR_INVALID_COMPONENT_NAME);
        EXT_BEGIN(AFSPLUS_EXT_REPLACE);
        request.name0 = (const uint8_t *)"tmp";
        request.name_length[0] = 3;
        request.name1 = (const uint8_t *)"x";
        request.name_length[1] = UINT32_MAX;
        EXT_SEND(DOSFALSE, ERROR_INVALID_COMPONENT_NAME);
        EXT_BEGIN(AFSPLUS_EXT_CLONE_FILE);
        request.object[0] = (uint64_t)root;
        request.name1 = (const uint8_t *)"x";
        request.name_length[1] = UINT32_MAX;
        EXT_SEND(DOSFALSE, ERROR_INVALID_COMPONENT_NAME);
        assert(event_count == 0);

        EXT_BEGIN(AFSPLUS_EXT_CLONE_RANGE);
        request.object[0] = file_object;
        request.object[1] = file_object;
        request.offset[0] = 4096;
        request.offset[1] = 8192;
        request.length = UINT64_C(0x100000000);
        EXT_SEND(DOSTRUE, 0);
        assert(events[0].operation == '5' && ext_seen[0] == 4096
            && ext_seen[2] == 8192 && ext_seen[3] == UINT64_C(0x100000000));

        EXT_BEGIN(AFSPLUS_EXT_PREALLOCATE);
        request.object[0] = file_object;
        request.offset[0] = 1;
        request.length = 2;
        EXT_SEND(DOSTRUE, 0);
        assert(events[0].operation == '6' && ext_seen[1] == 2);

        EXT_BEGIN(AFSPLUS_EXT_REPLACE);
        request.name0 = (const uint8_t *)"tmp";
        request.name_length[0] = 3;
        request.name1 = (const uint8_t *)"new";
        request.name_length[1] = 3;
        EXT_SEND(DOSTRUE, 0);
        assert_event(0, '7', "tmp", 0);
        assert(ext_seen[4] == 1);
        request.name1 = NULL;
        EXT_SEND(DOSFALSE, ERROR_BAD_NUMBER);

        EXT_BEGIN(AFSPLUS_EXT_ADVISE);
        request.object[0] = file_object;
        request.flags = 3;
        EXT_SEND(DOSTRUE, 0);
        assert(ext_seen[2] == 3 && request.output_flags == 9);

        /* A short JSON buffer learns the size it needs. */
        EXT_BEGIN(AFSPLUS_EXT_INFO_JSON);
        EXT_SEND(DOSTRUE, 0);
        assert(request.output_value == 4 && ext_seen[0] == 0);
        request.buffer = data;
        request.buffer_size = sizeof(data);
        EXT_SEND(DOSTRUE, 0);
        assert(data[0] == '{');

        /* The extent array is sized in bytes; a partial element is unused. */
        EXT_BEGIN(AFSPLUS_EXT_EXTENT_MAP);
        request.object[0] = file_object;
        request.offset[0] = 10;
        request.length = 20;
        request.buffer = extents;
        request.buffer_size = sizeof(extents) - 1;
        EXT_SEND(DOSTRUE, 0);
        assert(ext_seen[2] == 2 && request.output_count == 2);
        assert(request.output_flags == 1 && request.output_value == 30);

        /* A buffer for a hundred extents is served with sixty-four. */
        {
            static struct AfsplusArosExtent many_extents[100];

            request.buffer = many_extents;
            request.buffer_size = sizeof(many_extents);
            EXT_SEND(DOSTRUE, 0);
            assert(ext_seen[2] == 64 && request.output_count == 64);
        }

        EXT_BEGIN(AFSPLUS_EXT_LOOKUP_ID);
        request.name0 = (const uint8_t *)"ext";
        request.name_length[0] = 3;
        EXT_SEND(DOSTRUE, 0);
        assert_event(0, 'd', "ext", 0);
        assert(request.output_value == UINT64_C(0x1122334455));

        /* Attributes: the size always comes back, the bytes only when they
         * fit, and the mode travels in flags, the one field it may use. */
        {
            uint8_t value[16];

            memset(value, 0x7e, sizeof(value));
            EXT_BEGIN(AFSPLUS_EXT_GET_ATTRIBUTE);
            request.name0 = (const uint8_t *)"note";
            request.name_length[0] = 4;
            request.name1 = (const uint8_t *)"aros.tooltype";
            request.name_length[1] = 13;
            EXT_SEND(DOSTRUE, 0);
            assert_event(0, 'g', "aros.tooltype", 4);
            assert(request.output_value == 9);
            request.buffer = value;
            request.buffer_size = 8;
            EXT_SEND(DOSTRUE, 0);
            assert(request.output_value == 9 && value[0] == 0x7e);
            request.buffer_size = 9;
            EXT_SEND(DOSTRUE, 0);
            assert(memcmp(value, "DONOTWAIT", 9) == 0 && value[9] == 0x7e);
            request.name_length[1] = AFSPLUS_EXT_NAME_MAX + 1;
            EXT_SEND(DOSFALSE, ERROR_INVALID_COMPONENT_NAME);
            assert(event_count == 0);

            EXT_BEGIN(AFSPLUS_EXT_LIST_ATTRIBUTES);
            request.name0 = (const uint8_t *)"note";
            request.name_length[0] = 4;
            EXT_SEND(DOSTRUE, 0);
            assert_event(0, 'l', "note", 0);
            assert(request.output_value == 24);

            EXT_BEGIN(AFSPLUS_EXT_SET_ATTRIBUTE);
            request.name1 = (const uint8_t *)"user.kind";
            request.name_length[1] = 9;
            request.buffer = "text";
            request.buffer_size = 4;
            request.flags = AFSPLUS_AROS_ATTRIBUTE_CREATE;
            EXT_SEND(DOSTRUE, 0);
            assert_event(0, 's', "user.kind", 0);
            assert(stub_set_mode == AFSPLUS_AROS_ATTRIBUTE_CREATE);
            assert(stub_set_length == 4
                && memcmp(stub_set_value, "text", 4) == 0);
            request.buffer = NULL;
            EXT_SEND(DOSFALSE, ERROR_BAD_NUMBER);
            assert(event_count == 0);
            /* flags still means nothing to a reader. */
            EXT_BEGIN(AFSPLUS_EXT_LIST_ATTRIBUTES);
            request.flags = 1;
            EXT_SEND(DOSFALSE, ERROR_BAD_NUMBER);
        }

        /* The request the next case reuses. */
        EXT_BEGIN(AFSPLUS_EXT_LOOKUP_ID);
        request.name0 = (const uint8_t *)"ext";
        request.name_length[0] = 3;

        /* The paged walk and the health ring, which no target path could
         * reach before. */
        {
            uint8_t records[512];
            struct AfsplusArosHealthEvent health_events[4];
            uint64_t walk;

            EXT_BEGIN(AFSPLUS_EXT_DIR_OPEN);
            request.object[0] = (uint64_t)root;
            EXT_SEND(DOSTRUE, 0);
            assert(event_count == 1 && events[0].operation == 'i');
            walk = request.output_value;
            assert(walk == UINT64_C(0x5000));

            EXT_BEGIN(AFSPLUS_EXT_DIR_READ);
            request.offset[0] = walk;
            request.length = 16;
            request.buffer = records;
            request.buffer_size = sizeof(records);
            EXT_SEND(DOSTRUE, 0);
            assert(event_count == 1 && events[0].operation == 'j');
            assert(ext_seen[0] == sizeof(records) && ext_seen[1] == 16);
            assert(request.output_count == 1 && request.output_flags == 1);
            assert(memcmp(records + sizeof(struct AfsplusArosDirEntry),
                "e0", 2) == 0);
            /* A record limit beyond 32 bits is the caller's error, not a
             * silently truncated one. */
            request.length = UINT64_C(0x1000000000);
            EXT_SEND(DOSTRUE, 0);
            assert(ext_seen[1] == UINT32_MAX);
            request.buffer = NULL;
            EXT_SEND(DOSFALSE, ERROR_BAD_NUMBER);

            EXT_BEGIN(AFSPLUS_EXT_DIR_CLOSE);
            request.offset[0] = walk;
            EXT_SEND(DOSTRUE, 0);
            assert(event_count == 1 && events[0].operation == 'k');

            /* The health ring: what it hands over, and what it lost. */
            EXT_BEGIN(AFSPLUS_EXT_HEALTH_EVENTS);
            request.buffer = health_events;
            request.buffer_size = sizeof(health_events);
            EXT_SEND(DOSTRUE, 0);
            assert(request.output_count == 2);
            assert(health_events[0].sequence == 1
                && health_events[1].sequence == 2);
            assert(request.output_value == stub_health_dropped);
            /* A buffer for one event takes one; a buffer for none is not an
             * error, it is how a caller asks only what was lost. */
            request.buffer_size = sizeof(health_events[0]);
            EXT_SEND(DOSTRUE, 0);
            assert(request.output_count == 1);
            request.buffer = NULL;
            request.buffer_size = 0;
            EXT_SEND(DOSTRUE, 0);
            assert(request.output_count == 0
                && request.output_value == stub_health_dropped);

            /* The trace ring the handler owns, and its counters. */
            {
                struct afsp_trace_event trace[4];
                struct AfsplusArosTraceCounters counters;

                EXT_BEGIN(AFSPLUS_EXT_TRACE_EVENTS);
                request.buffer = trace;
                request.buffer_size = sizeof(trace[0]);
                EXT_SEND(DOSTRUE, 0);
                assert(request.output_count == 1 && trace[0].sequence == 1);
                assert(request.output_value == 5);
                request.buffer_size = sizeof(trace);
                EXT_SEND(DOSTRUE, 0);
                assert(request.output_count == 2 && trace[0].sequence == 1
                    && trace[0].timestamp == 1000);
                /* Drained: nothing left, and the loss count stays. */
                EXT_SEND(DOSTRUE, 0);
                assert(request.output_count == 0
                    && request.output_value == 5);

                memset(&counters, 0, sizeof(counters));
                counters.struct_size = sizeof(counters);
                EXT_BEGIN(AFSPLUS_EXT_TRACE_COUNTERS);
                request.buffer = &counters;
                request.buffer_size = sizeof(counters);
                EXT_SEND(DOSTRUE, 0);
                assert(counters.attached == 1 && counters.delivered == 11);
            }
        }

        /* A filesystem error travels in dp_Res2 and clears the outputs.
         * Start a request whose buffer outlives this call; the preceding
         * trace-counter buffer belonged to a completed inner scope. */
        EXT_BEGIN(AFSPLUS_EXT_CLONE_RANGE);
        request.object[0] = file_object;
        request.object[1] = file_object;
        ext_error = ERROR_OBJECT_NOT_FOUND;
        request.output_value = 5;
        EXT_SEND(DOSFALSE, ERROR_OBJECT_NOT_FOUND);
        /* A volume without the capability says "unknown action" at the C
         * boundary. Through the transport that value would tell the client
         * that the packet is unknown, and it would fall back. */
        ext_error = ERROR_ACTION_NOT_KNOWN;
        EXT_BEGIN(AFSPLUS_EXT_CLONE_RANGE);
        request.object[0] = file_object;
        request.object[1] = file_object;
        EXT_SEND(DOSFALSE, ERROR_NOT_IMPLEMENTED);
        ext_error = 0;

        /* The commit policy the handler applied, which it pushes into the
         * context and may push again: a mount that had no clock starts SYNC
         * and reports the delayed policy, late, once it has one. */
        {
            struct AfsplusExtCommitPolicy policy;

            memset(&policy, 0, sizeof(policy));
            policy.struct_size = sizeof(policy);
            EXT_BEGIN(AFSPLUS_EXT_COMMIT_POLICY);
            request.buffer = &policy;
            request.buffer_size = sizeof(policy) - 1;
            EXT_SEND(DOSFALSE, ERROR_BAD_NUMBER);
            request.buffer_size = sizeof(policy);
            EXT_SEND(DOSTRUE, 0);
            assert(policy.struct_size == sizeof(policy)
                && policy.policy == AFSPLUS_EXT_COMMIT_SYNC
                && policy.seconds == 0 && policy.late == 0);

            afsplus_aros_packet_set_commit_policy(context,
                AFSPLUS_EXT_COMMIT_DELAYED, 5, 1);
            memset(&policy, 0, sizeof(policy));
            policy.struct_size = sizeof(policy);
            EXT_SEND(DOSTRUE, 0);
            assert(policy.policy == AFSPLUS_EXT_COMMIT_DELAYED
                && policy.seconds == 5 && policy.late == 1);
            afsplus_aros_packet_set_commit_policy(context,
                AFSPLUS_EXT_COMMIT_SYNC, 0, 0);
        }


        initialize_packet(&packet, ACTION_END);
        packet.dp_Arg1 = writable_file.fh_Arg1;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        (void)root_id;
    }

    /* C2: ACTION_SET_COMMENT, and the comment in Examine, ExNext, ExamineFH
     * and ExAll records. */
    {
        union { struct FileInfoBlock fib; void *align; } block;
        union { uint8_t bytes[512]; void *align; } buffer;
        struct FileHandle commented;
        struct ExAllControl control;
        struct ExAllData *entry;
        char text[81];
        size_t first;

        reset_events();
        initialize_packet(&packet, ACTION_SET_COMMENT);
        packet.dp_Arg2 = (SIPTR)root;
        packet.dp_Arg3 = packet_bstr("dir/note");
        packet.dp_Arg4 = packet_bstr("draft two");
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
        assert_event(0, 'L', "dir", AFSPLUS_AROS_LOCK_SHARED);
        assert_event(1, 'C', "note", 0);
        assert(stub_comment_length == 9
            && memcmp(stub_comment, "draft two", 9) == 0);

        /* 79 characters is the most fib_Comment holds; 80 is refused before
         * the filesystem is reached and the stored comment stays. */
        memset(text, 'k', 80);
        text[80] = 0;
        reset_events();
        initialize_packet(&packet, ACTION_SET_COMMENT);
        packet.dp_Arg2 = (SIPTR)root;
        packet.dp_Arg3 = packet_bstr("note");
        packet.dp_Arg4 = packet_bstr(text);
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSFALSE
            && packet.dp_Res2 == ERROR_COMMENT_TOO_BIG);
        assert(event_count == 0 && stub_comment_length == 9);
        text[79] = 0;
        packet.dp_Arg4 = packet_bstr(text);
        initialize_packet(&packet, ACTION_SET_COMMENT);
        packet.dp_Arg2 = (SIPTR)root;
        packet.dp_Arg3 = packet_bstr("note");
        packet.dp_Arg4 = packet_bstr(text);
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE && stub_comment_length == 79);

        /* Examine: the lock's own object, addressed by the empty name. The
         * 79-character comment fills fib_Comment to its last byte. */
        reset_events();
        memset(&block, 0x7e, sizeof(block));
        initialize_packet(&packet, ACTION_EXAMINE_OBJECT);
        packet.dp_Arg1 = (SIPTR)root;
        packet.dp_Arg2 = (SIPTR)MKBADDR(&block.fib);
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
        assert_event(0, 'c', "", 0);
        assert(block.fib.fib_Comment[0] == 79);
        assert(memcmp(block.fib.fib_Comment + 1, text, 79) == 0);
        assert(sizeof(block.fib.fib_Comment) == 80);

        /* ExNext: the entry is named under the directory lock. */
        memcpy(stub_comment, "next", 4);
        stub_comment_length = 4;
        reset_events();
        initialize_packet(&packet, ACTION_EXAMINE_NEXT);
        packet.dp_Arg1 = (SIPTR)root;
        packet.dp_Arg2 = (SIPTR)MKBADDR(&block.fib);
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE);
        assert_event(0, 'c', "entry", 0);
        assert(block.fib.fib_Comment[0] == 4
            && memcmp(block.fib.fib_Comment + 1, "next", 5) == 0);

        /* ExamineFH has no lock and asks by file. */
        memset(&commented, 0, sizeof(commented));
        initialize_packet(&packet, ACTION_FINDOUTPUT);
        packet.dp_Arg1 = (SIPTR)MKBADDR(&commented);
        packet.dp_Arg2 = (SIPTR)root;
        packet.dp_Arg3 = packet_bstr("note");
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE);
        reset_events();
        initialize_packet(&packet, ACTION_EXAMINE_FH);
        packet.dp_Arg1 = commented.fh_Arg1;
        packet.dp_Arg2 = (SIPTR)MKBADDR(&block.fib);
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE);
        assert(events[0].operation == 'c' && events[0].access == 1);
        assert(block.fib.fib_Comment[0] == 4);
        initialize_packet(&packet, ACTION_END);
        packet.dp_Arg1 = commented.fh_Arg1;
        assert(afsplus_aros_packet_process(context, &packet) == 0);

        /* A comment that cannot be read fails the Examine: the block is not
         * reported as commentless. */
        stub_comment_error = ERROR_SEEK_ERROR;
        initialize_packet(&packet, ACTION_EXAMINE_OBJECT);
        packet.dp_Arg1 = (SIPTR)root;
        packet.dp_Arg2 = (SIPTR)MKBADDR(&block.fib);
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSFALSE
            && packet.dp_Res2 == ERROR_SEEK_ERROR);
        stub_comment_error = 0;

        /* ExAll: ED_COMMENT records carry the comment after the name and its
         * bytes count toward the fit; ED_DATE records never ask for it. */
        stub_directory_size = 2;
        memset(&control, 0, sizeof(control));
        memset(&buffer, 0x7e, sizeof(buffer));
        first = offsetof(struct ExAllData, ed_OwnerUID) + 3 + 5;
        reset_events();
        initialize_packet(&packet, ACTION_EXAMINE_ALL);
        packet.dp_Arg1 = (SIPTR)root;
        packet.dp_Arg2 = (SIPTR)buffer.bytes;
        /* One byte short of the first record with its comment. */
        packet.dp_Arg3 = (SIPTR)(first - 1);
        packet.dp_Arg4 = ED_COMMENT;
        packet.dp_Arg5 = (SIPTR)&control;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSFALSE
            && packet.dp_Res2 == ERROR_BUFFER_OVERFLOW);
        assert(control.eac_Entries == 0);
        packet.dp_Arg3 = (SIPTR)sizeof(buffer);
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSFALSE
            && packet.dp_Res2 == ERROR_NO_MORE_ENTRIES);
        assert(control.eac_Entries == 2);
        entry = (struct ExAllData *)buffer.bytes;
        assert(strcmp((char *)entry->ed_Name, "e0") == 0);
        assert(entry->ed_Comment == entry->ed_Name + 3);
        assert(strcmp((char *)entry->ed_Comment, "next") == 0);
        assert(strcmp((char *)entry->ed_Next->ed_Comment, "next") == 0);
        assert_event(0, 'c', "e0", 0);

        memset(&control, 0, sizeof(control));
        reset_events();
        packet.dp_Arg4 = ED_DATE;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(control.eac_Entries == 2 && event_count == 0);

        memset(&control, 0, sizeof(control));
        packet.dp_Arg4 = ED_OWNER;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(control.eac_Entries == 2);
        entry = (struct ExAllData *)buffer.bytes;
        assert(entry->ed_OwnerUID == 501 && entry->ed_OwnerGID == 0);
        assert(entry->ed_Next->ed_OwnerUID == 501);

        /* ED_OWNER ends immediately before ed_Size64, even with a buffer
         * that fits exactly the old prefix plus its two strings. */
        stub_directory_size = 1;
        memset(&control, 0, sizeof(control));
        memset(&buffer, 0x7e, sizeof(buffer));
        packet.dp_Arg4 = ED_OWNER;
        first = offsetof(struct ExAllData, ed_Size64) + 3 + 5;
        packet.dp_Arg3 = (SIPTR)first;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(control.eac_Entries == 1 && packet.dp_Res2 == ERROR_NO_MORE_ENTRIES);
        entry = (struct ExAllData *)buffer.bytes;
        assert(entry->ed_Name == buffer.bytes + offsetof(struct ExAllData, ed_Size64));
        assert(buffer.bytes[first] == 0x7e);

        memset(&control, 0, sizeof(control));
        memset(&buffer, 0x7e, sizeof(buffer));
        packet.dp_Arg4 = ED_SIZE64;
        stub_directory_wide = 1;
        packet.dp_Arg3 = (SIPTR)(sizeof(struct ExAllData) + 3 + 5 - 1);
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(control.eac_Entries == 0 && packet.dp_Res2 == ERROR_BUFFER_OVERFLOW);
        packet.dp_Arg3++;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(control.eac_Entries == 1);
        assert(entry->ed_Size64 == UINT64_C(0x100000007) && entry->ed_Size == 0);
        assert(entry->ed_OwnerUID == 501 && entry->ed_OwnerGID == 0);
        assert(strcmp((char *)entry->ed_Name, "e0") == 0);
        assert(buffer.bytes[packet.dp_Arg3] == 0x7e);
        memset(&control, 0, sizeof(control));
        stub_directory_wide = 2;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(control.eac_Entries == 1 && entry->ed_Size64 == UINT64_C(2147483648) && entry->ed_Size == 0);
        memset(&control, 0, sizeof(control));
        stub_directory_wide = 0;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(control.eac_Entries == 1 && entry->ed_Size64 == 10 && entry->ed_Size == 10);
        stub_comment_length = 0;
        stub_directory_size = -1;
    }

    /* C2: ACTION_EXAMINE_ALL over a five-entry directory. */
    {
        /* ED_DATE entry with a two-character name: fixed part up to
         * ed_Comment plus "eN\0", pointer-aligned. */
        const size_t one = (offsetof(struct ExAllData, ed_Comment) + 3
            + sizeof(void *) - 1) & ~(sizeof(void *) - 1);
        union { uint8_t bytes[256]; void *align; } buffer;
        struct ExAllControl control;
        struct ExAllData *entry;
        uint32_t rewinds;

        stub_directory_size = 5;
        memset(&control, 0, sizeof(control));
        memset(&buffer, 0x7e, sizeof(buffer));
        rewinds = rewind_count;

        /* Room for exactly two entries: the third is read, kept pending and
         * must come back first on the next call, never be lost. */
        initialize_packet(&packet, ACTION_EXAMINE_ALL);
        packet.dp_Arg1 = (SIPTR)root;
        packet.dp_Arg2 = (SIPTR)buffer.bytes;
        /* One byte short of the third entry's own bytes. */
        packet.dp_Arg3 = (SIPTR)(2 * one
            + offsetof(struct ExAllData, ed_Comment) + 3 - 1);
        packet.dp_Arg4 = ED_DATE;
        packet.dp_Arg5 = (SIPTR)&control;
        stub_minutes_west = 60;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
        assert(control.eac_Entries == 2 && control.eac_LastKey != 0);
        assert(rewind_count == rewinds + 1);
        entry = (struct ExAllData *)buffer.bytes;
        assert(strcmp((char *)entry->ed_Name, "e0") == 0);
        assert(entry->ed_Type == ST_LINKFILE && entry->ed_Size == 10);
        assert(entry->ed_Prot == 0x40);
        assert(entry->ed_Days == 0 && entry->ed_Mins == 1381
            && entry->ed_Ticks == 52);
        stub_minutes_west = 0;
        assert((uint8_t *)entry->ed_Next == buffer.bytes + one);
        entry = entry->ed_Next;
        assert(strcmp((char *)entry->ed_Name, "e1") == 0);
        assert(entry->ed_Size == 11 && entry->ed_Next == NULL);
        /* Nothing was written past the second entry. */
        assert(buffer.bytes[2 * one] == 0x7e);

        /* Continuation: no rewind, e2 first, then e3 and e4, then the end. */
        packet.dp_Arg3 = (SIPTR)sizeof(buffer);
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSFALSE
            && packet.dp_Res2 == ERROR_NO_MORE_ENTRIES);
        assert(control.eac_Entries == 3);
        assert(rewind_count == rewinds + 1);
        entry = (struct ExAllData *)buffer.bytes;
        assert(strcmp((char *)entry->ed_Name, "e2") == 0);
        assert(strcmp((char *)entry->ed_Next->ed_Name, "e3") == 0);
        assert(strcmp((char *)entry->ed_Next->ed_Next->ed_Name, "e4") == 0);
        assert(entry->ed_Next->ed_Next->ed_Next == NULL);

        /* ED_NAME entries carry the name only; a zero key restarts. */
        control.eac_LastKey = 0;
        packet.dp_Arg4 = ED_NAME;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res2 == ERROR_NO_MORE_ENTRIES);
        assert(control.eac_Entries == 5 && rewind_count == rewinds + 2);
        entry = (struct ExAllData *)buffer.bytes;
        assert(strcmp((char *)entry->ed_Name, "e0") == 0);
        assert((uint8_t *)entry->ed_Name
            == buffer.bytes + offsetof(struct ExAllData, ed_Type));

        /* A buffer too small for one entry keeps the entry and says so. */
        control.eac_LastKey = 0;
        packet.dp_Arg3 = 4;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSFALSE
            && packet.dp_Res2 == ERROR_BUFFER_OVERFLOW);
        assert(control.eac_Entries == 0);
        packet.dp_Arg3 = (SIPTR)sizeof(buffer);
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(control.eac_Entries == 5);
        assert(strcmp((char *)((struct ExAllData *)buffer.bytes)->ed_Name,
            "e0") == 0);

        /* Patterns need dos.library: refused so that dos.library emulates.
         * Unknown detail levels are ERROR_BAD_NUMBER. */
        control.eac_MatchString = (UBYTE *)"#?";
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSFALSE
            && packet.dp_Res2 == ERROR_ACTION_NOT_KNOWN);
        control.eac_MatchString = NULL;
        packet.dp_Arg4 = ED_SIZE64 + 1;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res2 == ERROR_BAD_NUMBER);

        /* An entry whose own bytes exactly fill the buffer fits, although
         * its alignment padding would not: two pointers plus "e0" and NUL. */
        memset(&buffer, 0x7e, sizeof(buffer));
        control.eac_LastKey = 0;
        control.eac_Entries = 7;
        packet.dp_Arg3 = (SIPTR)(offsetof(struct ExAllData, ed_Type) + 3);
        packet.dp_Arg4 = ED_NAME;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE && control.eac_Entries == 1);
        assert(strcmp((char *)((struct ExAllData *)buffer.bytes)->ed_Name,
            "e0") == 0);
        assert(buffer.bytes[offsetof(struct ExAllData, ed_Type) + 3] == 0x7e);

        /* An error return reports zero entries, never the previous count. */
        control.eac_Entries = 7;
        packet.dp_Arg4 = ED_SIZE64 + 1;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res2 == ERROR_BAD_NUMBER && control.eac_Entries == 0);

        /* A read failure after two packed entries returns those two; the
         * failure surfaces on the next call with an empty result. */
        control.eac_LastKey = 0;
        stub_directory_fail_at = 2;
        packet.dp_Arg3 = (SIPTR)sizeof(buffer);
        packet.dp_Arg4 = ED_NAME;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
        assert(control.eac_Entries == 2);
        stub_directory_fail_at = 2;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSFALSE
            && packet.dp_Res2 == ERROR_SEEK_ERROR);
        assert(control.eac_Entries == 0);

        /* One lock has one directory cursor. A second sequence takes it
         * over, and the first one's continuation is refused by value rather
         * than served from the second one's position. */
        {
            struct ExAllControl other;
            struct FileInfoBlock interleaved;

            memset(&other, 0, sizeof(other));
            stub_directory_size = 8;
            control.eac_LastKey = 0;
            packet.dp_Arg3 = (SIPTR)(2 * one);
            packet.dp_Arg4 = ED_DATE;
            assert(afsplus_aros_packet_process(context, &packet) == 0);
            assert(packet.dp_Res1 == DOSTRUE && control.eac_Entries == 2);

            packet.dp_Arg5 = (SIPTR)&other;
            assert(afsplus_aros_packet_process(context, &packet) == 0);
            assert(packet.dp_Res1 == DOSTRUE && other.eac_Entries == 2);
            assert(other.eac_LastKey != control.eac_LastKey);
            assert(strcmp((char *)((struct ExAllData *)buffer.bytes)->ed_Name,
                "e0") == 0);

            packet.dp_Arg5 = (SIPTR)&control;
            assert(afsplus_aros_packet_process(context, &packet) == 0);
            assert(packet.dp_Res1 == DOSFALSE
                && packet.dp_Res2 == ERROR_OBJECT_IN_USE);

            /* The owner continues exactly where it was: e2, e3. */
            packet.dp_Arg5 = (SIPTR)&other;
            assert(afsplus_aros_packet_process(context, &packet) == 0);
            assert(packet.dp_Res1 == DOSTRUE && other.eac_Entries == 2);
            assert(strcmp((char *)((struct ExAllData *)buffer.bytes)->ed_Name,
                "e2") == 0);

            /* ExNext on the same lock moves the cursor, so it ends the
             * sequence: the continuation is refused, not silently short. */
            {
                struct DosPacket next;

                initialize_packet(&next, ACTION_EXAMINE_NEXT);
                next.dp_Arg1 = (SIPTR)root;
                next.dp_Arg2 = (SIPTR)MKBADDR(&interleaved);
                assert(afsplus_aros_packet_process(context, &next) == 0);
                assert(next.dp_Res1 == DOSTRUE);
            }
            assert(afsplus_aros_packet_process(context, &packet) == 0);
            assert(packet.dp_Res1 == DOSFALSE
                && packet.dp_Res2 == ERROR_OBJECT_IN_USE);
            packet.dp_Arg5 = (SIPTR)&control;
        }

        /* Even a large buffer must return to the port between batches.
         * At an exact boundary the final call reports zero entries. */
        {
            union { uint8_t bytes[8192]; void *align; } large;
            for (int32_t count = 64; count <= 65; ++count)
            {
                int32_t seen = 0;
                stub_directory_size = count;
                memset(&control, 0, sizeof(control));
                initialize_packet(&packet, ACTION_EXAMINE_ALL);
                packet.dp_Arg1 = (SIPTR)root;
                packet.dp_Arg2 = (SIPTR)large.bytes;
                packet.dp_Arg3 = sizeof(large.bytes);
                packet.dp_Arg4 = ED_DATE;
                packet.dp_Arg5 = (SIPTR)&control;
                do
                {
                    assert(afsplus_aros_packet_process(context, &packet) == 0);
                    assert(control.eac_Entries <= 32);
                    if (packet.dp_Res1 == DOSTRUE)
                        assert(control.eac_Entries == 32);
                    entry = (struct ExAllData *)large.bytes;
                    for (ULONG i = 0; i < control.eac_Entries; ++i)
                    {
                        assert(entry != NULL && entry->ed_Size == (ULONG)seen + 10);
                        ++seen;
                        entry = entry->ed_Next;
                    }
                    assert(!control.eac_Entries || entry == NULL);
                    assert(stub_directory_at == seen);
                } while (packet.dp_Res1 == DOSTRUE);
                assert(packet.dp_Res2 == ERROR_NO_MORE_ENTRIES);
                assert(seen == count && control.eac_Entries == (ULONG)(count - 64));
            }
        }

        initialize_packet(&packet, ACTION_EXAMINE_ALL_END);
        packet.dp_Arg1 = (SIPTR)root;
        rewinds = rewind_count;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE && rewind_count == rewinds + 1);
        stub_directory_size = -1;
    }

    /* The ExAll pending slot owns the entire name across an undersized
     * retry, even when that name cannot be represented in a DOS FIB. */
    {
        union { uint8_t bytes[512]; void *align; } buffer;
        struct ExAllControl control;
        struct ExAllData *entry;

        stub_directory_size = 3;
        stub_long_entry = 1;
        memset(&control, 0, sizeof(control));
        initialize_packet(&packet, ACTION_EXAMINE_ALL);
        packet.dp_Arg1 = (SIPTR)root;
        packet.dp_Arg2 = (SIPTR)buffer.bytes;
        packet.dp_Arg3 = 128;
        packet.dp_Arg4 = ED_DATE;
        packet.dp_Arg5 = (SIPTR)&control;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE && control.eac_Entries == 1);
        entry = (struct ExAllData *)buffer.bytes;
        assert(strcmp((char *)entry->ed_Name, "e0") == 0);
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res2 == ERROR_BUFFER_OVERFLOW && control.eac_Entries == 0);
        packet.dp_Arg3 = sizeof(buffer.bytes);
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res2 == ERROR_NO_MORE_ENTRIES && control.eac_Entries == 2);
        assert(strlen((char *)entry->ed_Name) == 255 && entry->ed_Name[254] == 'x');
        assert(entry->ed_Size == 11 && entry->ed_Next != NULL);
        assert(strcmp((char *)entry->ed_Next->ed_Name, "e2") == 0);
        assert(entry->ed_Next->ed_Next == NULL);
        stub_directory_size = -1;
        stub_long_entry = -1;
    }

    /* C2: OpenFromLock consumes the lock wrapper; ChangeMode maps DOS modes. */
    {
        struct FileHandle from_lock;
        BPTR file_lock;
        uint32_t closes = close_count;

        initialize_packet(&packet, ACTION_LOCATE_OBJECT);
        packet.dp_Arg1 = (SIPTR)root;
        packet.dp_Arg2 = packet_bstr("data");
        packet.dp_Arg3 = SHARED_LOCK;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        file_lock = (BPTR)packet.dp_Res1;
        assert(file_lock != BNULL);

        /* A refused conversion leaves the lock usable. */
        memset(&from_lock, 0, sizeof(from_lock));
        stub_open_from_lock_error = ERROR_OBJECT_WRONG_TYPE;
        initialize_packet(&packet, ACTION_FH_FROM_LOCK);
        packet.dp_Arg1 = (SIPTR)MKBADDR(&from_lock);
        packet.dp_Arg2 = (SIPTR)file_lock;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSFALSE
            && packet.dp_Res2 == ERROR_OBJECT_WRONG_TYPE);
        assert(from_lock.fh_Arg1 == 0);
        stub_open_from_lock_error = 0;

        initialize_packet(&packet, ACTION_CHANGE_MODE);
        packet.dp_Arg1 = CHANGE_LOCK;
        packet.dp_Arg2 = (SIPTR)file_lock;
        packet.dp_Arg3 = EXCLUSIVE_LOCK;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE);
        assert(stub_changed_access == AFSPLUS_AROS_LOCK_EXCLUSIVE);
        assert(((struct FileLock *)BADDR(file_lock))->fl_Access
            == EXCLUSIVE_LOCK);
        /* A refused change keeps the published access. */
        stub_change_mode_error = ERROR_OBJECT_IN_USE;
        packet.dp_Arg3 = SHARED_LOCK;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSFALSE
            && packet.dp_Res2 == ERROR_OBJECT_IN_USE);
        assert(((struct FileLock *)BADDR(file_lock))->fl_Access
            == EXCLUSIVE_LOCK);
        stub_change_mode_error = 0;
        packet.dp_Arg3 = 12345;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res2 == ERROR_BAD_NUMBER);

        /* Conversion: the handle is published, the lock BPTR is dead and the
         * filesystem lock is never freed separately. */
        reset_events();
        initialize_packet(&packet, ACTION_FH_FROM_LOCK);
        packet.dp_Arg1 = (SIPTR)MKBADDR(&from_lock);
        packet.dp_Arg2 = (SIPTR)file_lock;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE && from_lock.fh_Arg1 != 0);
        assert(events[event_count - 1].operation == 'O');
        initialize_packet(&packet, ACTION_FREE_LOCK);
        packet.dp_Arg1 = (SIPTR)file_lock;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSFALSE
            && packet.dp_Res2 == ERROR_INVALID_LOCK);

        /* MODE_NEWFILE on a handle means exclusive. */
        initialize_packet(&packet, ACTION_CHANGE_MODE);
        packet.dp_Arg1 = CHANGE_FH;
        packet.dp_Arg2 = (SIPTR)MKBADDR(&from_lock);
        packet.dp_Arg3 = MODE_NEWFILE;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE);
        assert(events[event_count - 1].operation == 'M');
        assert(stub_changed_access == AFSPLUS_AROS_LOCK_EXCLUSIVE);
        packet.dp_Arg1 = 2;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res2 == ERROR_BAD_NUMBER);

        /* Record locks on that handle: unsigned 32-bit offsets, mode mapping,
         * and the collision reported by waiting and immediate modes. */
        reset_events();
        initialize_packet(&packet, ACTION_LOCK_RECORD);
        packet.dp_Arg1 = from_lock.fh_Arg1;
        packet.dp_Arg2 = (SIPTR)UINT32_C(0xF0000000);
        packet.dp_Arg3 = 64;
        packet.dp_Arg4 = REC_EXCLUSIVE_IMMED;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
        assert(stub_record_offset == UINT64_C(0xF0000000));
        assert(stub_record_length == 64 && stub_record_exclusive == 1);
        packet.dp_Arg4 = REC_SHARED;
        stub_record_error = ERROR_LOCK_COLLISION;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(stub_record_exclusive == 0);
        assert(packet.dp_Res1 == DOSFALSE
            && packet.dp_Res2 == ERROR_LOCK_TIMEOUT);
        packet.dp_Arg4 = REC_SHARED_IMMED;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res2 == ERROR_LOCK_COLLISION);
        stub_record_error = 0;
        packet.dp_Arg4 = REC_SHARED_IMMED + 1;
        event_count = 0;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res2 == ERROR_BAD_NUMBER && event_count == 0);
        /* The 64-bit packets carry full-width ranges; the classic packet
         * given the same bits keeps only the low 32. */
        UQUAD wide_offset = UINT64_C(0x500000010);
        UQUAD wide_length = UINT64_C(0x200000000);
        initialize_packet(&packet, ACTION_LOCK_RECORD64);
        packet.dp_Arg1 = from_lock.fh_Arg1;
        packet.dp_Arg2 = (SIPTR)&wide_offset;
        packet.dp_Arg3 = (SIPTR)&wide_length;
        packet.dp_Arg4 = REC_SHARED_IMMED;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE);
        assert(events[event_count - 1].operation == 'k');
        assert(stub_record_offset == UINT64_C(0x500000010));
        assert(stub_record_length == UINT64_C(0x200000000));
        packet.dp_Type = ACTION_LOCK_RECORD;
        packet.dp_Arg2 = (SIPTR)INT64_C(0x500000010);
        packet.dp_Arg3 = (SIPTR)INT64_C(0x200000000);
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(stub_record_offset == UINT64_C(0x10));
        assert(stub_record_length == 0);
        initialize_packet(&packet, ACTION_FREE_RECORD64);
        packet.dp_Arg1 = from_lock.fh_Arg1;
        packet.dp_Arg2 = (SIPTR)&wide_offset;
        packet.dp_Arg3 = (SIPTR)&wide_length;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
        assert(stub_record_length == UINT64_C(0x200000000));
        assert(events[event_count - 1].operation == 'u');
        assert(stub_record_offset == UINT64_C(0x500000010));

        {
            LONG actions[] = { ACTION_LOCK_RECORD64, ACTION_FREE_RECORD64 };
            size_t i;
            uint32_t before = event_count;
            for (i = 0; i < sizeof(actions)/sizeof(actions[0]); i++)
            {
                initialize_packet(&packet, actions[i]);
                packet.dp_Arg1 = from_lock.fh_Arg1;
                packet.dp_Arg3 = (SIPTR)&wide_length;
                packet.dp_Arg4 = REC_SHARED_IMMED;
                assert(afsplus_aros_packet_process(context, &packet) == 0);
                assert(packet.dp_Res1 == DOSFALSE && packet.dp_Res2 == ERROR_BAD_NUMBER);
                packet.dp_Arg2 = (SIPTR)&wide_offset;
                packet.dp_Arg3 = 0;
                assert(afsplus_aros_packet_process(context, &packet) == 0);
                assert(packet.dp_Res2 == ERROR_BAD_NUMBER && event_count == before);
            }
        }
        initialize_packet(&packet, ACTION_FREE_RECORD);
        packet.dp_Arg1 = from_lock.fh_Arg1;
        packet.dp_Arg2 = 8;
        packet.dp_Arg3 = 16;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE);
        assert(events[event_count - 1].operation == 'u');
        assert(stub_record_offset == 8 && stub_record_length == 16);
        packet.dp_Arg1 = 0;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res2 == ERROR_INVALID_LOCK);

        /* Waiting modes with a timeout: the packet is kept, not answered,
         * and comes back through the complete callback. */
        {
            struct DosPacket first;
            struct DosPacket second;
            struct DosPacket third;
            struct FileHandle other;
            struct DosPacket many[17];
            size_t index;

            completed_count = 0;
            stub_record_error = ERROR_LOCK_COLLISION;
            initialize_packet(&first, ACTION_LOCK_RECORD);
            first.dp_Arg1 = from_lock.fh_Arg1;
            first.dp_Arg2 = 100;
            first.dp_Arg3 = 10;
            first.dp_Arg4 = REC_EXCLUSIVE;
            first.dp_Arg5 = 10;
            first.dp_Res1 = 0x5a5a;
            first.dp_Res2 = 0x5a5a;
            assert(afsplus_aros_packet_process(context, &first)
                == AFSPLUS_AROS_PACKET_DEFERRED);
            assert(first.dp_Res1 == 0x5a5a && first.dp_Res2 == 0x5a5a);
            second = first;
            second.dp_Arg2 = 200;
            second.dp_Arg4 = REC_SHARED;
            second.dp_Arg5 = 30;
            assert(afsplus_aros_packet_process(context, &second)
                == AFSPLUS_AROS_PACKET_DEFERRED);
            assert(afsplus_aros_packet_waiting(context) == 2);
            assert(completed_count == 0);

            /* Nine ticks expire nobody; the tenth expires the first only. */
            afsplus_aros_packet_elapsed(context, 9);
            assert(completed_count == 0);
            afsplus_aros_packet_elapsed(context, 1);
            assert(completed_count == 1 && completed[0] == &first);
            assert(first.dp_Res1 == DOSFALSE
                && first.dp_Res2 == ERROR_LOCK_TIMEOUT);
            assert(afsplus_aros_packet_waiting(context) == 1);

            /* A free that does not release the awaited range: the waiter is
             * retried, collides again and keeps its place and its time. */
            stub_free_succeeds = 1;
            reset_events();
            initialize_packet(&packet, ACTION_FREE_RECORD);
            packet.dp_Arg1 = from_lock.fh_Arg1;
            packet.dp_Arg2 = 8;
            packet.dp_Arg3 = 16;
            assert(afsplus_aros_packet_process(context, &packet) == 0);
            assert(packet.dp_Res1 == DOSTRUE);
            assert(event_count == 2 && events[0].operation == 'u'
                && events[1].operation == 'k' && events[1].access == 0);
            assert(completed_count == 1);
            assert(afsplus_aros_packet_waiting(context) == 1);

            /* The free that releases it: the waiter is granted before the
             * freeing packet returns, with the range it asked for. */
            stub_record_error = 0;
            assert(afsplus_aros_packet_process(context, &packet) == 0);
            assert(completed_count == 2 && completed[1] == &second);
            assert(second.dp_Res1 == DOSTRUE && second.dp_Res2 == 0);
            assert(stub_record_offset == 200 && stub_record_exclusive == 0);
            assert(afsplus_aros_packet_waiting(context) == 0);
            /* Twenty ticks were left; time passing later touches nothing. */
            afsplus_aros_packet_elapsed(context, 1000);
            assert(completed_count == 2);

            /* A retry that fails for another reason ends the wait with that
             * reason. */
            stub_record_error = ERROR_LOCK_COLLISION;
            third = first;
            assert(afsplus_aros_packet_process(context, &third)
                == AFSPLUS_AROS_PACKET_DEFERRED);
            stub_record_error = ERROR_NO_FREE_STORE;
            assert(afsplus_aros_packet_process(context, &packet) == 0);
            assert(completed_count == 3 && completed[2] == &third);
            assert(third.dp_Res1 == DOSFALSE
                && third.dp_Res2 == ERROR_NO_FREE_STORE);

            /* A file that closes takes its waiting packet with it, before the
             * filesystem forgets the handle; another file's waiter stays. */
            memset(&other, 0, sizeof(other));
            initialize_packet(&packet, ACTION_FINDOUTPUT);
            packet.dp_Arg1 = (SIPTR)MKBADDR(&other);
            packet.dp_Arg2 = (SIPTR)root;
            packet.dp_Arg3 = packet_bstr("other");
            assert(afsplus_aros_packet_process(context, &packet) == 0);
            assert(packet.dp_Res1 == DOSTRUE);
            stub_record_error = ERROR_LOCK_COLLISION;
            third = first;
            third.dp_Arg1 = other.fh_Arg1;
            assert(afsplus_aros_packet_process(context, &third)
                == AFSPLUS_AROS_PACKET_DEFERRED);
            second = first;
            assert(afsplus_aros_packet_process(context, &second)
                == AFSPLUS_AROS_PACKET_DEFERRED);
            initialize_packet(&packet, ACTION_END);
            packet.dp_Arg1 = other.fh_Arg1;
            assert(afsplus_aros_packet_process(context, &packet) == 0);
            assert(packet.dp_Res1 == DOSTRUE);
            assert(completed_count == 4 && completed[3] == &third);
            assert(third.dp_Res2 == ERROR_INVALID_LOCK);
            assert(afsplus_aros_packet_waiting(context) == 1);
            afsplus_aros_packet_elapsed(context, 10);
            assert(completed_count == 5 && completed[4] == &second);

            /* The table is bounded: the seventeenth waiter answers at once.
             * The others expire together, oldest first. */
            completed_count = 0;
            for (index = 0; index < 17; index++)
            {
                many[index] = first;
                many[index].dp_Arg5 = 5;
                assert(afsplus_aros_packet_process(context, &many[index])
                    == (index < 16 ? AFSPLUS_AROS_PACKET_DEFERRED : 0));
            }
            assert(many[16].dp_Res1 == DOSFALSE
                && many[16].dp_Res2 == ERROR_LOCK_TIMEOUT);
            assert(afsplus_aros_packet_waiting(context) == 16);
            afsplus_aros_packet_elapsed(context, 5);
            assert(completed_count == 16
                && afsplus_aros_packet_waiting(context) == 0);
            for (index = 0; index < 16; index++)
                assert(completed[index] == &many[index]
                    && many[index].dp_Res2 == ERROR_LOCK_TIMEOUT);
            stub_record_error = 0;
            stub_free_succeeds = 0;
            completed_count = 0;
            /* "other" was closed in this block. */
            closes++;
        }

        initialize_packet(&packet, ACTION_END);
        packet.dp_Arg1 = from_lock.fh_Arg1;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE && close_count == closes + 1);
    }

    /* C2: ACTION_RENAME_DISK: prepare the DOS node, relabel the volume,
     * commit the node. */
    reset_events();
    initialize_packet(&packet, ACTION_RENAME_DISK);
    packet.dp_Arg1 = packet_bstr("Work");
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
    assert_event(0, 'V', "Work", 0);
    assert(strcmp(relabel_phases, "PC") == 0);
    assert(relabelled_length == 4 && memcmp(relabelled, "Work", 4) == 0);
    /* A label the volume refuses aborts the preparation: the node keeps
     * its name. */
    stub_label_error = ERROR_INVALID_COMPONENT_NAME;
    packet.dp_Arg1 = packet_bstr("a:b");
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSFALSE
        && packet.dp_Res2 == ERROR_INVALID_COMPONENT_NAME);
    assert(strcmp(relabel_phases, "PCPA") == 0);
    assert(relabelled_length == 4);
    stub_label_error = 0;
    /* A handler that cannot prepare leaves the volume untouched. */
    stub_relabel_prepare_error = ERROR_OBJECT_IN_USE;
    reset_events();
    packet.dp_Arg1 = packet_bstr("Busy");
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSFALSE
        && packet.dp_Res2 == ERROR_OBJECT_IN_USE);
    assert(strcmp(relabel_phases, "PCPAP") == 0 && event_count == 0);
    stub_relabel_prepare_error = 0;

    /* C2: ACTION_WRITE_PROTECT carries the flag and the 32-bit pass key. */
    initialize_packet(&packet, ACTION_WRITE_PROTECT);
    packet.dp_Arg1 = DOSTRUE;
    packet.dp_Arg2 = (SIPTR)UINT32_C(0xC0FFEE42);
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
    assert(stub_protect == 1 && stub_protect_key == UINT32_C(0xC0FFEE42));
    packet.dp_Arg1 = DOSFALSE;
    packet.dp_Arg2 = 1;
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSFALSE
        && packet.dp_Res2 == ERROR_DISK_WRITE_PROTECTED);
    assert(stub_protect == 1);
    packet.dp_Arg2 = (SIPTR)UINT32_C(0xC0FFEE42);
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE && stub_protect == 0);
    /* A revision-8 library has the group and lacks the entry point. */
    {
        struct AfsplusArosPacketContext *older = NULL;

        stub_revision = 8;
        assert(afsplus_aros_packet_create(&config, &older) == 0);
        stub_revision = AFSPLUS_AROS_INTERFACE_REVISION;
        reset_events();
        packet.dp_Arg1 = DOSTRUE;
        assert(afsplus_aros_packet_process(older, &packet) == 0);
        assert(packet.dp_Res1 == DOSFALSE
            && packet.dp_Res2 == ERROR_ACTION_NOT_KNOWN);
        assert(event_count == 0 && stub_protect == 0);
        assert(afsplus_aros_packet_destroy(older) == 0);
    }

    /* C8: notification requests map to watches; fired watches are delivered
     * after the packet that caused them. */
    {
        struct NotifyRequest first;

        memset(&first, 0, sizeof(first));
        memset(&second, 0, sizeof(second));
        first.nr_FullName = (STRPTR)"AFS+:Prefs/settings";
        first.nr_MsgCount = 9;
        second.nr_FullName = (STRPTR)"AFS+:Prefs";
        second.nr_Flags = NRF_NOTIFY_INITIAL;

        reset_events();
        initialize_packet(&packet, ACTION_ADD_NOTIFY);
        packet.dp_Arg1 = (SIPTR)&first;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
        assert(first.nr_Handler == config.handler_port);
        /* The requester's message count is not the handler's to reset. */
        assert(first.nr_MsgCount == 9);
        /* Parent resolved from the volume root, leaf watched by name. */
        assert_event(0, 'L', "Prefs", AFSPLUS_AROS_LOCK_SHARED);
        assert_event(1, 'W', "settings", 0);
        assert(delivered_count == 0);

        assert(afsplus_aros_packet_notify_registered(context, &first) == 1);
        assert(afsplus_aros_packet_notify_registered(context, &second) == 0);
        assert(afsplus_aros_packet_notify_registered(context, NULL) == 0);

        /* The same request twice is refused. */
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSFALSE
            && packet.dp_Res2 == ERROR_OBJECT_IN_USE);

        /* NRF_NOTIFY_INITIAL on an existing object delivers at once. */
        initialize_packet(&packet, ACTION_ADD_NOTIFY);
        packet.dp_Arg1 = (SIPTR)&second;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE);
        assert(delivered_count == 1 && delivered[0] == &second);

        /* Watches 500 (first) and 501 (second) fire during an unrelated
         * packet: both requests are delivered once, unknown id 777 to
         * nobody. */
        delivered_count = 0;
        stub_fired[0] = 501;
        stub_fired[1] = 777;
        stub_fired[2] = 500;
        stub_fired_count = 3;
        initialize_packet(&packet, ACTION_IS_FILESYSTEM);
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(delivered_count == 2);
        assert(delivered[0] == &second && delivered[1] == &first);
        /* Nothing fired: nothing delivered. */
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(delivered_count == 2);

        /* Removal stops delivery for that request only. */
        initialize_packet(&packet, ACTION_REMOVE_NOTIFY);
        packet.dp_Arg1 = (SIPTR)&first;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSTRUE && stub_removed_watches == 1);
        assert(afsplus_aros_packet_notify_registered(context, &first) == 0);
        assert(afsplus_aros_packet_notify_registered(context, &second) == 1);
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSFALSE
            && packet.dp_Res2 == ERROR_OBJECT_NOT_FOUND);
        delivered_count = 0;
        stub_fired[0] = 500;
        stub_fired[1] = 501;
        stub_fired_count = 2;
        initialize_packet(&packet, ACTION_IS_FILESYSTEM);
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(delivered_count == 1 && delivered[0] == &second);
        /* "second" stays registered for the ACTION_DIE cases below. */
    }

    /* C8 through the transport: an extension watch records that it fired
     * until WATCH_TAKE reads it, and no NotifyRequest delivery sees it. */
    {
        struct AfsplusExtRequest request;
        uint32_t removed = stub_removed_watches;
        uint64_t watch;

        EXT_BEGIN(AFSPLUS_EXT_WATCH_ADD);
        request.name0 = (const uint8_t *)"Prefs";
        request.name_length[0] = 5;
        EXT_SEND(DOSTRUE, 0);
        assert_event(0, 'W', "Prefs", 0);
        watch = request.output_value;
        assert(watch == 502);

        EXT_BEGIN(AFSPLUS_EXT_WATCH_TAKE);
        request.offset[0] = watch;
        request.output_flags = 7;
        EXT_SEND(DOSTRUE, 0);
        assert(request.output_flags == 0);

        /* Fired with the NotifyRequest's 501 during an unrelated packet:
         * the request is delivered, the extension watch only flagged. */
        delivered_count = 0;
        stub_fired[0] = 502;
        stub_fired[1] = 501;
        stub_fired_count = 2;
        initialize_packet(&packet, ACTION_IS_FILESYSTEM);
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(delivered_count == 1 && delivered[0] == &second);
        EXT_SEND(DOSTRUE, 0);
        assert(request.output_flags == 1);
        /* Taking clears it. */
        EXT_SEND(DOSTRUE, 0);
        assert(request.output_flags == 0);

        /* Two changes between takes are one. */
        stub_fired[0] = 502;
        stub_fired_count = 1;
        initialize_packet(&packet, ACTION_IS_FILESYSTEM);
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        stub_fired[0] = 502;
        stub_fired_count = 1;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        EXT_SEND(DOSTRUE, 0);
        assert(request.output_flags == 1);
        EXT_SEND(DOSTRUE, 0);
        assert(request.output_flags == 0);
        /* A change still undrained when the take arrives is seen by it. */
        stub_fired[0] = 502;
        stub_fired_count = 1;
        EXT_SEND(DOSTRUE, 0);
        assert(request.output_flags == 1);

        /* A NotifyRequest's watch is not the transport's to read or drop,
         * and an unknown one is not found. */
        request.offset[0] = 501;
        EXT_SEND(DOSFALSE, ERROR_OBJECT_NOT_FOUND);
        EXT_BEGIN(AFSPLUS_EXT_WATCH_REMOVE);
        request.offset[0] = 501;
        EXT_SEND(DOSFALSE, ERROR_OBJECT_NOT_FOUND);
        assert(stub_removed_watches == removed);
        assert(afsplus_aros_packet_notify_registered(context, &second) == 1);
        request.offset[0] = 999;
        EXT_SEND(DOSFALSE, ERROR_OBJECT_NOT_FOUND);

        /* ACTION_REMOVE_NOTIFY with no request does not reach it either. */
        initialize_packet(&packet, ACTION_REMOVE_NOTIFY);
        packet.dp_Arg1 = 0;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == DOSFALSE
            && packet.dp_Res2 == ERROR_OBJECT_NOT_FOUND);

        request.offset[0] = watch;
        EXT_SEND(DOSTRUE, 0);
        assert(stub_removed_watches == removed + 1);
        EXT_SEND(DOSFALSE, ERROR_OBJECT_NOT_FOUND);
        EXT_BEGIN(AFSPLUS_EXT_WATCH_TAKE);
        request.offset[0] = watch;
        EXT_SEND(DOSFALSE, ERROR_OBJECT_NOT_FOUND);
        /* Removing it restored the count the ACTION_DIE cases expect. */
        stub_removed_watches = removed;
    }

    /* AddBuffers: ACTION_MORE_CACHE grows or shrinks the read cache from
     * what is in force, never below zero, and answers the new size. */
    {
        uint32_t calls = stub_cache_calls;

        initialize_packet(&packet, ACTION_MORE_CACHE);
        packet.dp_Arg1 = 100;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == 164 && packet.dp_Res2 == 0);
        assert(stub_cache_blocks == 164 && stub_cache_calls == calls + 1);
        packet.dp_Arg1 = -1000;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == 0 && packet.dp_Res2 == 0);
        assert(stub_cache_blocks == 0);
        packet.dp_Arg1 = 100000;
        assert(afsplus_aros_packet_process(context, &packet) == 0);
        assert(packet.dp_Res1 == 8192);
        stub_cache_blocks = 64;
    }

    /* C1 control: a library without the later groups makes the same packets
     * unknown actions, and no boundary function is reached. */
    {
        struct AfsplusArosPacketContext *old_context = NULL;

        stub_groups = AFSPLUS_AROS_GROUP_BASE;
        assert(afsplus_aros_packet_create(&config, &old_context) == 0);
        reset_events();
        initialize_packet(&packet, ACTION_SET_PROTECT);
        packet.dp_Arg3 = packet_bstr("note");
        assert(afsplus_aros_packet_process(old_context, &packet) == 0);
        assert(packet.dp_Res1 == DOSFALSE
            && packet.dp_Res2 == ERROR_ACTION_NOT_KNOWN);
        initialize_packet(&packet, ACTION_MAKE_LINK);
        packet.dp_Arg2 = packet_bstr("alias");
        packet.dp_Arg3 = (SIPTR)"real";
        packet.dp_Arg4 = LINK_SOFT;
        assert(afsplus_aros_packet_process(old_context, &packet) == 0);
        assert(packet.dp_Res1 == DOSFALSE
            && packet.dp_Res2 == ERROR_ACTION_NOT_KNOWN);
        initialize_packet(&packet, ACTION_SET_COMMENT);
        packet.dp_Arg3 = packet_bstr("note");
        packet.dp_Arg4 = packet_bstr("text");
        assert(afsplus_aros_packet_process(old_context, &packet) == 0);
        assert(packet.dp_Res1 == DOSFALSE
            && packet.dp_Res2 == ERROR_ACTION_NOT_KNOWN);
        /* Packets by type and failures by code, exactly. This context has
         * answered SET_PROTECT, MAKE_LINK and SET_COMMENT, each once and each
         * with ERROR_ACTION_NOT_KNOWN. */
        {
            struct AfsplusExtRequest request;
            struct AfsplusExtPacketCount counts[8];
            struct DosPacket unknown;
            uint32_t index;

            memset(&request, 0, sizeof(request));
            request.magic = AFSPLUS_EXT_MAGIC;
            request.version = AFSPLUS_EXT_VERSION;
            request.header_size = sizeof(request);
            request.operation = AFSPLUS_EXT_PACKET_COUNTS;
            request.buffer = counts;
            request.buffer_size = sizeof(counts);
            initialize_packet(&packet, ACTION_AFSPLUS_EXT);
            packet.dp_Arg1 = (SIPTR)&request;
            memset(counts, 0x7e, sizeof(counts));
            assert(afsplus_aros_packet_process(old_context, &packet) == 0);
            assert(packet.dp_Res1 == DOSTRUE);
            assert(request.output_count == 3 && request.output_value == 3);
            assert(counts[0].key == ACTION_SET_PROTECT
                && counts[0].count == 1 && counts[0].failed == 1);
            assert(counts[1].key == ACTION_MAKE_LINK && counts[1].count == 1);
            assert(counts[2].key == ACTION_SET_COMMENT
                && counts[2].failed == 1);
            assert(counts[3].key == 0x7e7e7e7e);

            request.flags = AFSPLUS_EXT_COUNT_BY_ERROR;
            assert(afsplus_aros_packet_process(old_context, &packet) == 0);
            assert(request.output_count == 1 && request.output_value == 1);
            assert(counts[0].key == ERROR_ACTION_NOT_KNOWN
                && counts[0].count == 3 && counts[0].failed == 3);

            /* The two requests above succeeded and are counted by now; a
             * short buffer gets a prefix and the size of the whole. */
            request.flags = AFSPLUS_EXT_COUNT_BY_ACTION;
            request.buffer_size = 2 * sizeof(counts[0]) + 5;
            memset(counts, 0x7e, sizeof(counts));
            assert(afsplus_aros_packet_process(old_context, &packet) == 0);
            assert(request.output_count == 2 && request.output_value == 4);
            assert(counts[2].key == 0x7e7e7e7e);
            request.buffer_size = sizeof(counts);
            assert(afsplus_aros_packet_process(old_context, &packet) == 0);
            assert(counts[3].key == ACTION_AFSPLUS_EXT
                && counts[3].count == 3 && counts[3].failed == 0);
            request.flags = 2;
            assert(afsplus_aros_packet_process(old_context, &packet) == 0);
            assert(packet.dp_Res2 == ERROR_BAD_NUMBER);

            /* Sixty-four types are counted by name; the rest share one
             * record, which comes last and loses no packet. */
            for (index = 0; index < 70; index++)
            {
                initialize_packet(&unknown, (LONG)(900000 + index));
                assert(afsplus_aros_packet_process(old_context, &unknown)
                    == 0);
                assert(unknown.dp_Res2 == ERROR_ACTION_NOT_KNOWN);
            }
            {
                static struct AfsplusExtPacketCount all[70];

                request.flags = AFSPLUS_EXT_COUNT_BY_ACTION;
                request.buffer = all;
                request.buffer_size = sizeof(all);
                assert(afsplus_aros_packet_process(old_context, &packet)
                    == 0);
                assert(request.output_count == 65
                    && request.output_value == 65);
                assert(all[63].key == 900000 + 59 && all[63].count == 1);
                assert(all[64].key == AFSPLUS_EXT_COUNT_OTHER
                    && all[64].count == 10 && all[64].failed == 10);
                request.flags = AFSPLUS_EXT_COUNT_BY_ERROR;
                assert(afsplus_aros_packet_process(old_context, &packet)
                    == 0);
                assert(request.output_count == 2);
                assert(all[0].key == ERROR_ACTION_NOT_KNOWN
                    && all[0].count == 73);
                assert(all[1].key == ERROR_BAD_NUMBER && all[1].count == 1);
            }
        }

        /* The extension packet itself is known; it reports which groups it
         * can reach, and an operation of an absent group is unknown. */
        {
            struct AfsplusExtRequest request;
            uint8_t byte;

            memset(&request, 0, sizeof(request));
            request.magic = AFSPLUS_EXT_MAGIC;
            request.version = AFSPLUS_EXT_VERSION;
            request.header_size = sizeof(request);
            request.operation = AFSPLUS_EXT_INTERFACE;
            initialize_packet(&packet, ACTION_AFSPLUS_EXT);
            packet.dp_Arg1 = (SIPTR)&request;
            assert(afsplus_aros_packet_process(old_context, &packet) == 0);
            assert(packet.dp_Res1 == DOSTRUE);
            assert(request.output_value == AFSPLUS_AROS_GROUP_BASE);
            /* A handler without a clock cannot stamp a change. That too is
             * not "unknown packet": a client that fell back here would move
             * the file position for a write that cannot succeed either. */
            {
                struct AfsplusArosPacketContext *clockless = NULL;

                stub_groups = UINT64_C(0x1FFFF);
                config.now = NULL;
                assert(afsplus_aros_packet_create(&config, &clockless) == 0);
                config.now = packet_now;
                stub_groups = AFSPLUS_AROS_GROUP_BASE;
                request.operation = AFSPLUS_EXT_REPLACE;
                request.name0 = (const uint8_t *)"a";
                request.name_length[0] = 1;
                request.name1 = (const uint8_t *)"b";
                request.name_length[1] = 1;
                reset_events();
                assert(afsplus_aros_packet_process(clockless, &packet) == 0);
                assert(packet.dp_Res1 == DOSFALSE
                    && packet.dp_Res2 == ERROR_NOT_IMPLEMENTED);
                assert(event_count == 0);
                assert(afsplus_aros_packet_destroy(clockless) == 0);
                request.name0 = NULL;
                request.name1 = NULL;
                request.name_length[0] = 0;
                request.name_length[1] = 0;
            }

            /* Never ERROR_ACTION_NOT_KNOWN from inside the transport: that
             * value tells a client the packet itself is unknown. */
            request.operation = AFSPLUS_EXT_INFO_JSON;
            request.buffer = &byte;
            request.buffer_size = 1;
            assert(afsplus_aros_packet_process(old_context, &packet) == 0);
            assert(packet.dp_Res1 == DOSFALSE
                && packet.dp_Res2 == ERROR_NOT_IMPLEMENTED);
        }
        assert(event_count == 0);
        assert(afsplus_aros_packet_destroy(old_context) == 0);

        stub_groups = 0;
        assert(afsplus_aros_packet_create(&config, &old_context)
            == ERROR_BAD_NUMBER);
        stub_groups = UINT64_C(0xFFFF);

        /* A handler shell without a delivery callback cannot notify, so the
         * request is an unknown action and no watch is created. */
        {
            struct NotifyRequest request;

            memset(&request, 0, sizeof(request));
            request.nr_FullName = (STRPTR)"AFS+:x";
            config.notify = NULL;
            config.relabel = NULL;
            config.complete = NULL;
            config.trace_take = NULL;
            assert(afsplus_aros_packet_create(&config, &old_context) == 0);
            reset_events();
            initialize_packet(&packet, ACTION_ADD_NOTIFY);
            packet.dp_Arg1 = (SIPTR)&request;
            assert(afsplus_aros_packet_process(old_context, &packet) == 0);
            assert(packet.dp_Res1 == DOSFALSE
                && packet.dp_Res2 == ERROR_ACTION_NOT_KNOWN);
            assert(event_count == 0);
            /* Nor can it rename its DOS node, so the label stays untouched. */
            initialize_packet(&packet, ACTION_RENAME_DISK);
            packet.dp_Arg1 = packet_bstr("Work");
            assert(afsplus_aros_packet_process(old_context, &packet) == 0);
            assert(packet.dp_Res1 == DOSFALSE
                && packet.dp_Res2 == ERROR_ACTION_NOT_KNOWN);
            assert(event_count == 0);
            /* A context destroyed with a waiter hands the packet back before
             * it closes the file the packet names. */
            {
                struct AfsplusArosPacketContext *dying = NULL;
                struct FileHandle held;
                struct DosPacket waiter;
                uint32_t closes_before;
                uint32_t fsyncs_before;

                config.complete = packet_complete;
                assert(afsplus_aros_packet_create(&config, &dying) == 0);
                config.complete = NULL;
                memset(&held, 0, sizeof(held));
                initialize_packet(&packet, ACTION_FINDOUTPUT);
                packet.dp_Arg1 = (SIPTR)MKBADDR(&held);
                packet.dp_Arg3 = packet_bstr("held");
                assert(afsplus_aros_packet_process(dying, &packet) == 0);
                stub_record_error = ERROR_LOCK_COLLISION;
                initialize_packet(&waiter, ACTION_LOCK_RECORD);
                waiter.dp_Arg1 = held.fh_Arg1;
                waiter.dp_Arg3 = 4;
                waiter.dp_Arg4 = REC_SHARED;
                waiter.dp_Arg5 = 50;
                assert(afsplus_aros_packet_process(dying, &waiter)
                    == AFSPLUS_AROS_PACKET_DEFERRED);
                stub_record_error = 0;
                completed_count = 0;
                closes_before = close_count;
                fsyncs_before = fsync_count;
                assert(afsplus_aros_packet_destroy(dying) == 0);
                assert(completed_count == 1 && completed[0] == &waiter);
                assert(waiter.dp_Res1 == DOSFALSE
                    && waiter.dp_Res2 == ERROR_DEVICE_NOT_MOUNTED);
                assert(close_count == closes_before + 1);
                /* A dismount is a durability point: the writable file still
                 * open is synchronised before it is closed. */
                assert(fsync_count == fsyncs_before + 1);
                completed_count = 0;
            }

            /* Nor can it take a packet back later: a waiting record lock
             * with a timeout still answers at once. */
            {
                struct FileHandle plain;

                memset(&plain, 0, sizeof(plain));
                initialize_packet(&packet, ACTION_FINDOUTPUT);
                packet.dp_Arg1 = (SIPTR)MKBADDR(&plain);
                packet.dp_Arg3 = packet_bstr("plain");
                assert(afsplus_aros_packet_process(old_context, &packet) == 0);
                assert(packet.dp_Res1 == DOSTRUE);
                stub_record_error = ERROR_LOCK_COLLISION;
                initialize_packet(&packet, ACTION_LOCK_RECORD);
                packet.dp_Arg1 = plain.fh_Arg1;
                packet.dp_Arg3 = 4;
                packet.dp_Arg4 = REC_EXCLUSIVE;
                packet.dp_Arg5 = 50;
                assert(afsplus_aros_packet_process(old_context, &packet) == 0);
                assert(packet.dp_Res1 == DOSFALSE
                    && packet.dp_Res2 == ERROR_LOCK_TIMEOUT);
                assert(afsplus_aros_packet_waiting(old_context) == 0);
                stub_record_error = 0;
            }
            assert(afsplus_aros_packet_destroy(old_context) == 0);
            config.notify = packet_notify;
            config.relabel = packet_relabel;
            config.complete = packet_complete;
            config.trace_take = stub_trace_take;
        }
    }

    /* A library that offers the PATHS group resolves a path in one call:
     * the same packets, no lock per component and no free of one. Every
     * case above ran against a library without the group, which is the
     * fallback loop. */
    {
        struct AfsplusArosPacketContext *paths = NULL;
        BPTR paths_root;

        stub_groups = UINT64_C(0x1FFFF) | AFSPLUS_AROS_GROUP_PATHS;
        assert(afsplus_aros_packet_create(&config, &paths) == 0);
        reset_events();
        initialize_packet(&packet, ACTION_LOCATE_OBJECT);
        packet.dp_Arg2 = packet_bstr("");
        packet.dp_Arg3 = SHARED_LOCK;
        assert(afsplus_aros_packet_process(paths, &packet) == 0);
        assert(packet.dp_Res1 != 0 && packet.dp_Res2 == 0);
        paths_root = (BPTR)packet.dp_Res1;
        assert(event_count == 1);
        assert_event(0, 'A', "", AFSPLUS_AROS_LOCK_SHARED);

        reset_events();
        initialize_packet(&packet, ACTION_LOCATE_OBJECT);
        packet.dp_Arg1 = (SIPTR)paths_root;
        packet.dp_Arg2 = packet_bstr("AFS+:one//two");
        packet.dp_Arg3 = EXCLUSIVE_LOCK;
        assert(afsplus_aros_packet_process(paths, &packet) == 0);
        assert(packet.dp_Res1 != 0 && packet.dp_Res2 == 0);
        assert(event_count == 1);
        assert_event(0, 'A', "AFS+:one//two", AFSPLUS_AROS_LOCK_EXCLUSIVE);
        /* A leaf operation resolves the parent prefix, separator included,
         * with the same one call. */
        reset_events();
        initialize_packet(&packet, ACTION_CREATE_DIR);
        packet.dp_Arg1 = (SIPTR)paths_root;
        packet.dp_Arg2 = packet_bstr("parent/newdir");
        assert(afsplus_aros_packet_process(paths, &packet) == 0);
        assert(packet.dp_Res1 != 0 && packet.dp_Res2 == 0);
        assert(event_count == 3);
        assert_event(0, 'A', "parent/", AFSPLUS_AROS_LOCK_SHARED);
        assert_event(1, 'C', "newdir", 0);
        assert(events[2].operation == 'F');

        /* The error of the failing component is the packet's error. */
        reset_events();
        stub_locate_path_error = ERROR_OBJECT_NOT_FOUND;
        initialize_packet(&packet, ACTION_LOCATE_OBJECT);
        packet.dp_Arg1 = (SIPTR)paths_root;
        packet.dp_Arg2 = packet_bstr("gone/leaf");
        packet.dp_Arg3 = SHARED_LOCK;
        assert(afsplus_aros_packet_process(paths, &packet) == 0);
        assert(packet.dp_Res1 == DOSFALSE
            && packet.dp_Res2 == ERROR_OBJECT_NOT_FOUND);
        assert(event_count == 1);
        stub_locate_path_error = 0;
        assert(afsplus_aros_packet_destroy(paths) == 0);
        stub_groups = UINT64_C(0xFFFF);
    }

    initialize_packet(&packet, ACTION_DIE);
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSFALSE && packet.dp_Res2 == ERROR_OBJECT_IN_USE);

    initialize_packet(&packet, ACTION_INHIBIT);
    packet.dp_Arg1 = DOSTRUE;
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSFALSE && packet.dp_Res2 == ERROR_OBJECT_IN_USE);
    assert(flush_count == 0);

    initialize_packet(&packet, ACTION_FREE_LOCK);
    packet.dp_Arg1 = (SIPTR)located;
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
    initialize_packet(&packet, ACTION_FREE_LOCK);
    packet.dp_Arg1 = (SIPTR)created;
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
    initialize_packet(&packet, ACTION_FREE_LOCK);
    packet.dp_Arg1 = (SIPTR)root;
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);

    /* No lock or file is open, but "second" is registered and its nr_Handler
     * names this port: the handler must not die under it. */
    initialize_packet(&packet, ACTION_DIE);
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSFALSE && packet.dp_Res2 == ERROR_OBJECT_IN_USE);
    assert(afsplus_aros_packet_should_quit(context) == 0);
    assert(second.nr_Handler == config.handler_port);
    initialize_packet(&packet, ACTION_REMOVE_NOTIFY);
    packet.dp_Arg1 = (SIPTR)&second;
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE && stub_removed_watches == 2);

    /* An extension watch names no port: it does not hold the handler, and
     * the handler's end removes it. */
    {
        struct AfsplusExtRequest request;

        EXT_BEGIN(AFSPLUS_EXT_WATCH_ADD);
        request.name0 = (const uint8_t *)"left";
        request.name_length[0] = 4;
        EXT_SEND(DOSTRUE, 0);
    }

    /* A context destroyed with a live registration detaches the request, so
     * a later EndNotify sends nothing to the vanished port. */
    {
        struct AfsplusArosPacketContext *doomed = NULL;
        struct NotifyRequest orphan;

        memset(&orphan, 0, sizeof(orphan));
        orphan.nr_FullName = (STRPTR)"AFS+:orphan";
        assert(afsplus_aros_packet_create(&config, &doomed) == 0);
        initialize_packet(&packet, ACTION_ADD_NOTIFY);
        packet.dp_Arg1 = (SIPTR)&orphan;
        assert(afsplus_aros_packet_process(doomed, &packet) == 0);
        assert(orphan.nr_Handler == config.handler_port);
        assert(afsplus_aros_packet_destroy(doomed) == 0);
        assert(orphan.nr_Handler == NULL);
        assert(stub_removed_watches == 3);
    }

    initialize_packet(&packet, ACTION_INHIBIT);
    packet.dp_Arg1 = DOSTRUE;
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
    assert(flush_count == 1);

    initialize_packet(&packet, ACTION_INHIBIT);
    packet.dp_Arg1 = DOSTRUE;
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
    assert(flush_count == 1);

    initialize_packet(&packet, ACTION_INHIBIT);
    packet.dp_Arg1 = DOSFALSE;
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);

    initialize_packet(&packet, ACTION_INHIBIT);
    packet.dp_Arg1 = DOSTRUE;
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
    assert(flush_count == 2);

    stub_disk_in_use=0;
    initialize_packet(&packet, ACTION_DIE);
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
    assert(afsplus_aros_packet_should_quit(context) == 1);
    assert(flush_count == 3);

    assert(afsplus_aros_packet_destroy(context) == 0);
    assert(stub_removed_watches == 4);

    /* An unplugged unit still honours an active snapshot reader. Once
     * released, shutdown cannot write another commit to the missing disk. */
    assert(afsplus_aros_packet_create(&config, &context) == 0);
    afsplus_aros_packet_media_removed(context);
    initialize_packet(&packet, ACTION_DISK_INFO);
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSFALSE && packet.dp_Res2 == ERROR_NO_DISK);
    stub_disk_in_use = 1;
    initialize_packet(&packet, ACTION_DIE);
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSFALSE && packet.dp_Res2 == ERROR_OBJECT_IN_USE);
    assert(!afsplus_aros_packet_should_quit(context));
    stub_disk_in_use = 0;
    initialize_packet(&packet, ACTION_DIE);
    assert(afsplus_aros_packet_process(context, &packet) == 0);
    assert(packet.dp_Res1 == DOSTRUE && packet.dp_Res2 == 0);
    assert(afsplus_aros_packet_should_quit(context));
    assert(flush_count == 3);
    assert(afsplus_aros_packet_destroy(context) == 0);
    dos64_packets(config, 1);
    dos64_packets(config, 0);
    snapshot_packets(config);
    blank_medium_format_packets(config);
    subtree_packets(config);
    puts("afsplus packet stub: PASS");
    return 0;
}
