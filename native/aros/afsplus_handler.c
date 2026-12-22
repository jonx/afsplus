/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * Native AROS handler shell for the Mountable Alpha-0 bridge.
 *
 * This file deliberately lives in the AFS+ repository so the driver can ship
 * independently of any AROS source-tree integration. It owns Exec/DOS
 * resources; packet and partition semantics remain in their independently
 * tested modules.
 */

#define USE_INLINE_STDARG

#include <aros/asmcall.h>
#include <aros/debug.h>
#include <aros/stdc/string.h>
#include <exec/types.h>
#include <devices/input.h>
#include <devices/inputevent.h>
#include <devices/newstyle.h>
#include <devices/timer.h>
#include <devices/trackdisk.h>
#include <dos/dos.h>
#include <dos/dosextens.h>
#include <dos/filehandler.h>
#include <dos/notify.h>
#include <exec/errors.h>
#include <exec/execbase.h>
#include <exec/interrupts.h>
#include <exec/memory.h>
#include <exec/pm.h>
#include <libraries/locale.h>
#include <proto/dos.h>
#include <proto/exec.h>
#include <proto/locale.h>
#include <proto/execlock.h>
#include <resources/execlock.h>
#include <aros/types/spinlock_s.h>
#include <libraries/security.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#include "afsplus_claim.h"
#include "afsplus_locale.h"
#include "afsplus_commit_tick.h"
#include "afsplus_control.h"
#include "afsplus_packet.h"
#include "afsplus_trackdisk.h"
#include "afsplus_security.h"
#include "afsplus_authority.h"

#ifndef TD_READ64
#define TD_READ64 (CMD_NONSTD + 15)
#define TD_WRITE64 (CMD_NONSTD + 16)
#endif

#define AFSPLUS_UNIX_TO_AMIGA_EPOCH INT64_C(252460800)
#define AFSPLUS_SECONDS_PER_DAY INT64_C(86400)
#define AFSPLUS_SECONDS_PER_MINUTE INT64_C(60)
#define AFSPLUS_TICKS_PER_SECOND UINT32_C(50)
#define AFSPLUS_MAX_NSD_COMMANDS UINT32_C(256)

#ifndef AFSPLUS_AROS_TRACE_STARTUP
#define AFSPLUS_AROS_TRACE_STARTUP 0
#endif

/* A mount made before timer.device can be opened asks for it again while it
 * serves packets. Built with this at 0 it does not, which is how the boot
 * gate's negative control reproduces the session-long SYNC mount. */
#ifndef AFSPLUS_AROS_COMMIT_RETRY
#define AFSPLUS_AROS_COMMIT_RETRY 1
#endif

#if AFSPLUS_AROS_TRACE_STARTUP && defined(__aarch64__)
#include <aros/apple/startup.h>
#include <proto/kernel.h>
#endif

#if defined(__AROSEXEC_SMP__)
#include <resources/task.h>
#include <proto/task.h>

/*
 * The handler keeps what its processes share under atomics and
 * execlock.resource, never under Forbid() alone (the heap, the thread keys,
 * the security base, the medium claims): it may run on every CPU. Exec
 * starts it on the boot CPU only, where every volume's packets would wait
 * behind the programs that send them, and those behind the handler's long
 * commits. The threads it starts inherit the mask.
 */
static void afsplus_aros_run_anywhere(struct ExecBase *SysBase)
{
    APTR TaskResBase = OpenResource((CONST_STRPTR)"task.resource");

    if (TaskResBase != NULL)
        SetTaskAffinity(FindTask(NULL), (APTR)TASKAFFINITY_ANY);
}
#endif

/*
 * MacAROS's Rust std port obtains process arguments through these globals.
 * A DOS handler is entered through handler(SysBase), not main(argc, argv), so
 * its argument vector is intentionally empty for the complete process life.
 */
int aros_argc = 0;
char **aros_argv = NULL;

struct AfsplusArosHandler {
    struct ExecBase *SysBase;
    struct DosLibrary *DOSBase;
    struct LocaleBase *LocaleBase;
    struct Process *process;
    struct MsgPort *handler_port;
    struct DosList *device_node;
    struct FileSysStartupMsg *startup;
    struct DosEnvec *environment;
    struct MsgPort *device_port;
    struct IOExtTD *device_request;
    struct DosList *volume_node;
    struct AfsplusArosTrackdisk trackdisk;
    struct AfsplusArosDevice device;
    struct AfsplusAros *filesystem;
    struct AfsplusArosPacketContext *packets;
    /* Reply port of the NotifyMessages this handler sent, and how many of
     * them are still out. The port must outlive every one of them. */
    struct MsgPort *notify_port;
    uint32_t notify_outstanding;
    /* timer.device, open only to time waiting record locks. Without it the
     * packet layer gets no complete callback and such locks never wait. */
    struct MsgPort *timer_port;
    struct timerequest *timer_request;
    uint32_t timer_open;
    uint32_t timer_pending;
    /* Delayed commit (ADR-121): the longest a change waits, 0 for SYNC,
     * whether the Control string named it, whether the library delays, and
     * whether changes wait now, which keeps the timer running. */
    uint32_t commit_seconds;
    uint32_t snapshot_max_edit_records;
    uint32_t snapshot_max_views;
    uint32_t snapshot_reclaim_records;
    uint32_t format_snapshots;
    uint32_t backup_policy;
    uint32_t restore_policy;
    uint32_t cache_auto;
    uint32_t commit_named;
    uint32_t commit_delayed;
    uint32_t commit_pending;
    /* Whether a packet that may have changed the volume arrived since the
     * library was last asked what is due, and how many batches asked
     * nothing since; see afsplus_commit_tick.h. */
    uint32_t commit_changed;
    uint32_t commit_quiet;
    /* A mount made before timer.device can be opened runs SYNC. It is right
     * and only slower, so the mount succeeds; these two carry the later
     * attempt to get the clock after all, and whether it worked. */
    uint32_t commit_retry;
    uint32_t commit_late;
    uint32_t commit_retry_packets;
    /* Exec's reset callback, which has this process write the volume before
     * the machine goes off or restarts; see shutdown_callback(). */
    struct Interrupt shutdown_interrupt;
    struct Task *shutdown_waiter;
    int32_t shutdown_bit;
    uint32_t shutdown_registered;
    uint32_t shutting_down;
    uint8_t *bounce;
    uintptr_t dma_mask;
    uint32_t bounce_size;
    uint32_t use_dma_mask;
    uint32_t device_open;
    uint32_t media_removed;
    uint32_t volume_registered;
    uint32_t read_only;
    /* From the DOSDriver Control string. */
    uint32_t mount_flags;
    uint32_t name_encoding;
    /* The preallocated queue the trace sink hands its events to, empty
     * unless the Control string asked for it. See afsplus_aros_trace_emit. */
    struct afsp_trace_event *trace_ring;
    uint32_t trace_capacity;
    uint32_t trace_count;
    uint32_t trace_next;
    uint64_t trace_dropped;
    uint16_t read_command;
    uint16_t write_command;
    uint32_t supports_64bit_offsets;
    const char *startup_stage;
};

#if AFSPLUS_AROS_TRACE_STARTUP && defined(__aarch64__)
static void afsplus_aros_startup_trace(
    struct ExecBase *SysBase, ULONG event)
{
    struct KernelBase *KernelBase = OpenResource(
        (CONST_STRPTR)"kernel.resource");
    intptr_t image_start;
    intptr_t image_size;
    uint8_t *image;
    uint32_t sectors;
    uint64_t header_offset;
    volatile uint32_t *trace;

    if (KernelBase == NULL)
        return;
    image_start = KrnGetSystemAttr(AROS_APPLE_KATTR_BOOT_IMAGE_START);
    image_size = KrnGetSystemAttr(AROS_APPLE_KATTR_BOOT_IMAGE_SIZE);
    if (image_start <= 0 || image_size < 512)
        return;
    image = (uint8_t *)(uintptr_t)image_start;
    sectors = (uint32_t)image[19] | ((uint32_t)image[20] << 8);
    if (sectors == 0) {
        sectors = (uint32_t)image[32] | ((uint32_t)image[33] << 8) |
            ((uint32_t)image[34] << 16) | ((uint32_t)image[35] << 24);
    }
    header_offset = ((uint64_t)sectors * 512U + 4095U) & ~UINT64_C(4095);
    if (sectors == 0 || header_offset > (uint64_t)image_size ||
        UINT64_C(80) > (uint64_t)image_size - header_offset ||
        memcmp(image + header_offset, "AFSPRAM", 7) != 0)
        return;
    trace = (volatile uint32_t *)(image + header_offset + 64U);
    trace[0] = (uint32_t)event;
    trace[1] += 1U;
}
#elif AFSPLUS_AROS_TRACE_STARTUP
static void afsplus_aros_startup_trace(
    struct ExecBase *SysBase, ULONG event)
{
    (void)SysBase;
    bug("[AFSPLUS-EVENT] 0x%08lx\n", (unsigned long)event);
}
#else
#define afsplus_aros_startup_trace(SysBase, event) ((void)0)
#endif

void afsplus_aros_trace_stage(const char *stage)
{
#if AFSPLUS_AROS_TRACE_STARTUP && !defined(__aarch64__)
    bug("[AFSPLUS-STARTUP] %s\n", stage);
#else
    (void)stage;
#endif
}

static void set_startup_stage(struct AfsplusArosHandler *handler,
    const char *stage)
{
#if AFSPLUS_AROS_TRACE_STARTUP && defined(__aarch64__)
    uint32_t hash = UINT32_C(2166136261);
    const unsigned char *cursor = (const unsigned char *)stage;
#endif

    handler->startup_stage = stage;
    afsplus_aros_trace_stage(stage);
#if AFSPLUS_AROS_TRACE_STARTUP && defined(__aarch64__)
    while (*cursor != 0) {
        hash ^= *cursor++;
        hash *= UINT32_C(16777619);
    }
    afsplus_aros_startup_trace(handler->SysBase,
        UINT32_C(0x30000000) | (hash & UINT32_C(0x00ffffff)));
#endif
}

static void reply_packet(struct MsgPort *handler_port,
    struct ExecBase *SysBase, struct DosPacket *packet)
{
    struct MsgPort *reply_port = packet->dp_Port;
    struct Message *message = packet->dp_Link;

    packet->dp_Port = handler_port;
    message->mn_Node.ln_Name = (char *)packet;
    PutMsg(reply_port, message);
}

void afsplus_aros_trace_emit(void *context,
    const struct afsp_trace_event *event);
uint32_t afsplus_aros_trace_take(struct AfsplusArosHandler *handler,
    struct afsp_trace_event *events, uint32_t capacity, uint64_t *dropped);

/* afsplus_packet.h: the trace ring of this handler. */
static uint32_t packet_trace_take(void *context,
    struct afsp_trace_event *events, uint32_t capacity, uint64_t *dropped)
{
    return afsplus_aros_trace_take(context, events, capacity, dropped);
}

/* A packet the packet layer had kept comes back with its result stored. */
static void packet_complete(void *context, struct DosPacket *packet)
{
    struct AfsplusArosHandler *handler = context;

    reply_packet(handler->handler_port, handler->SysBase, packet);
}

/* Waiting record locks are timed in steps of this many 1/50 s ticks, so a
 * wait may last up to one step longer than asked. */
#define AFSPLUS_AROS_WAIT_STEP_TICKS UINT32_C(5)

static void open_wait_timer(struct AfsplusArosHandler *handler)
{
    struct ExecBase *SysBase = handler->SysBase;

    handler->timer_port = CreateMsgPort();
    if (handler->timer_port == NULL)
        return;
    handler->timer_request = (struct timerequest *)CreateIORequest(
        handler->timer_port, sizeof(*handler->timer_request));
    if (handler->timer_request != NULL
        && OpenDevice((CONST_STRPTR)"timer.device", UNIT_VBLANK,
            (struct IORequest *)handler->timer_request, 0) == 0)
    {
        handler->timer_open = 1;
        return;
    }
    if (handler->timer_request != NULL)
        DeleteIORequest((struct IORequest *)handler->timer_request);
    handler->timer_request = NULL;
    DeleteMsgPort(handler->timer_port);
    handler->timer_port = NULL;
}

static void close_wait_timer(struct AfsplusArosHandler *handler)
{
    struct ExecBase *SysBase = handler->SysBase;

    if (handler->timer_port == NULL)
        return;
    if (handler->timer_pending)
    {
        AbortIO((struct IORequest *)handler->timer_request);
        WaitIO((struct IORequest *)handler->timer_request);
        handler->timer_pending = 0;
    }
    if (handler->timer_open)
        CloseDevice((struct IORequest *)handler->timer_request);
    handler->timer_open = 0;
    DeleteIORequest((struct IORequest *)handler->timer_request);
    handler->timer_request = NULL;
    DeleteMsgPort(handler->timer_port);
    handler->timer_port = NULL;
}

static int32_t packet_now(void *context, int64_t *unix_seconds,
    uint32_t *nanoseconds);

/* Collects an expired step, commits delayed changes that are due, and keeps
 * one step running while a packet or a change waits. */
static void run_wait_timer(struct AfsplusArosHandler *handler)
{
    struct ExecBase *SysBase = handler->SysBase;

    if (!handler->timer_open)
        return;
    if (handler->timer_pending
        && CheckIO((struct IORequest *)handler->timer_request) != NULL)
    {
        WaitIO((struct IORequest *)handler->timer_request);
        handler->timer_pending = 0;
        afsplus_aros_packet_elapsed(handler->packets,
            AFSPLUS_AROS_WAIT_STEP_TICKS);
    }
    /* Packets that only read have given the library nothing to commit:
     * such a batch reads no clock and makes no call (afsplus_commit_tick.h
     * has the rule and why the bounds of ADR-121 stand). */
    if (handler->commit_delayed
        && afsplus_commit_tick_due(handler->commit_pending,
            handler->commit_changed, &handler->commit_quiet))
    {
        int64_t seconds;
        uint32_t nanoseconds;
        uint32_t pending = 1;

        /* A commit that fails is in the health log; the changes still
         * wait, and the next step tries again. */
        if (packet_now(handler, &seconds, &nanoseconds) == 0)
            (void)afsplus_aros_commit_due(handler->filesystem, seconds,
                nanoseconds, &pending);
        handler->commit_pending = pending;
        handler->commit_changed = 0;
    }
    if (!handler->timer_pending
        && (afsplus_aros_packet_waiting(handler->packets) != 0
            || handler->commit_pending))
    {
        handler->timer_request->tr_node.io_Command = TR_ADDREQUEST;
        handler->timer_request->tr_time.tv_secs = 0;
        handler->timer_request->tr_time.tv_micro =
            AFSPLUS_AROS_WAIT_STEP_TICKS * UINT32_C(20000);
        SendIO((struct IORequest *)handler->timer_request);
        handler->timer_pending = 1;
    }
}

/* Asks the library for the delayed policy the mount wants. The caller has
 * the timer by this point; the library refuses a volume whose format has no
 * intent-log data updates with ERROR_ACTION_NOT_KNOWN. */
static int32_t apply_commit_policy(struct AfsplusArosHandler *handler)
{
    int32_t error = afsplus_aros_set_commit_policy(handler->filesystem,
        handler->commit_seconds * UINT32_C(1000), UINT32_C(1000));

    if (error == 0)
    {
        handler->commit_delayed = 1;
        /* The first batch asks, whatever it holds. */
        handler->commit_changed = 1;
    }
    return error;
}

/* Publishes the policy in force, which AFSPLUS_EXT_COMMIT_POLICY answers and
 * AFSPlusInfo prints. */
static void report_commit_policy(struct AfsplusArosHandler *handler)
{
    afsplus_aros_packet_set_commit_policy(handler->packets,
        handler->commit_delayed
            ? AFSPLUS_EXT_COMMIT_DELAYED : AFSPLUS_EXT_COMMIT_SYNC,
        handler->commit_delayed ? handler->commit_seconds : 0,
        handler->commit_late);
}

/* A mount that started without timer.device tries for it again while it
 * serves packets, once every this many, and never again after an attempt has
 * settled the question. Nothing wakes the handler for this, so the packets
 * are the clock. */
#define AFSPLUS_AROS_COMMIT_RETRY_PACKETS UINT32_C(64)

static void retry_commit_policy(struct AfsplusArosHandler *handler)
{
    struct ExecBase *SysBase = handler->SysBase;
    int32_t error;

    (void)SysBase;

    if (handler->filesystem == NULL || !handler->commit_retry)
        return;
    if (++handler->commit_retry_packets < AFSPLUS_AROS_COMMIT_RETRY_PACKETS)
        return;
    handler->commit_retry_packets = 0;
    open_wait_timer(handler);
    if (!handler->timer_open)
        return;
    /* Everything that waits on the clock takes it at this one moment: the
     * delayed commit below, and the record locks the packet layer parks. */
    afsplus_aros_packet_set_complete(handler->packets, packet_complete);
    handler->commit_retry = 0;
    error = apply_commit_policy(handler);
    if (error == 0)
        handler->commit_late = 1;
    report_commit_policy(handler);
    bug("[AFSPLUS] timer.device opened after the mount; commit policy %s"
        " (error %d)\n", handler->commit_delayed ? "delayed" : "SYNC",
        (int)error);
}

/*
 * System shutdown. A delayed mount keeps changes in memory for a second or
 * more, so a file saved just before a restart would be gone after it. Exec
 * calls this at the filesystem level (SD_PRI_DOS), before the storage
 * drivers and whatever turns the machine off, from a task of its own that
 * may wait, and gives up on it after a while. The library belongs to the
 * handler process, so that is asked to write the volume and this waits until
 * it has. A shutdown in supervisor mode can wait for nothing and gets no
 * flush.
 */
#pragma GCC diagnostic push
/* AROS_INTH1 declares the registers this does not use. */
#pragma GCC diagnostic ignored "-Wunused-parameter"
static AROS_INTH1(shutdown_callback, struct AfsplusArosHandler *, handler)
{
    AROS_INTFUNC_INIT

    struct ExecBase *SysBase = handler->SysBase;

    if (handler->shutdown_interrupt.is_Node.ln_Type & 0x80)
        return FALSE;
    SetSignal(0, SIGF_SINGLE);
    handler->shutdown_waiter = FindTask(NULL);
    Signal(&handler->process->pr_Task, 1UL << handler->shutdown_bit);
    Wait(SIGF_SINGLE);
    return FALSE;

    AROS_INTFUNC_EXIT
}
#pragma GCC diagnostic pop

/* Without a free signal bit the mount goes on as it did before there was a
 * callback: its changes reach the disk when they are due. */
static void open_shutdown(struct AfsplusArosHandler *handler)
{
    struct ExecBase *SysBase = handler->SysBase;

    handler->shutdown_bit = AllocSignal(-1);
    if (handler->shutdown_bit < 0)
        return;
    handler->shutdown_interrupt.is_Node.ln_Pri = SD_PRI_DOS;
    handler->shutdown_interrupt.is_Node.ln_Name = (char *)"afsplus-handler";
    handler->shutdown_interrupt.is_Code =
        (VOID_FUNC)(void (*)(void))shutdown_callback;
    handler->shutdown_interrupt.is_Data = handler;
    AddResetCallback(&handler->shutdown_interrupt);
    handler->shutdown_registered = 1;
}

static void close_shutdown(struct AfsplusArosHandler *handler)
{
    struct ExecBase *SysBase = handler->SysBase;

    if (!handler->shutdown_registered)
        return;
    RemResetCallback(&handler->shutdown_interrupt);
    FreeSignal(handler->shutdown_bit);
    handler->shutdown_registered = 0;
}

/* Once the system goes down nothing waits any more: what a program still
 * writes is on the disk before the handler sleeps again. */
static void write_for_shutdown(struct AfsplusArosHandler *handler,
    uint32_t asked)
{
    struct ExecBase *SysBase = handler->SysBase;

    if (asked)
        handler->shutting_down = 1;
    if (handler->shutting_down && (asked || handler->commit_changed)
        && handler->filesystem != NULL && !handler->media_removed)
    {
        int32_t error = afsplus_aros_flush(handler->filesystem);

        if (error != 0)
            bug("[AFSPLUS] the volume could not be written before the"
                " shutdown: error %d\n", (int)error);
    }
    if (asked && handler->shutdown_waiter != NULL)
    {
        Signal(handler->shutdown_waiter, SIGF_SINGLE);
        handler->shutdown_waiter = NULL;
    }
}

static void *packet_allocate(void *context, size_t size)
{
    struct AfsplusArosHandler *handler = context;
    struct ExecBase *SysBase = handler->SysBase;

    if (size == 0 || size > UINT32_MAX)
        return NULL;
    return AllocMem((ULONG)size, MEMF_PUBLIC | MEMF_CLEAR);
}

static void packet_free(void *context, void *allocation, size_t size)
{
    struct AfsplusArosHandler *handler = context;
    struct ExecBase *SysBase = handler->SysBase;

    if (allocation != NULL && size != 0 && size <= UINT32_MAX)
        FreeMem(allocation, (ULONG)size);
}

/* Delivers one change notification as the AROS FAT handler does: a signal,
 * or a NotifyMessage unless NRF_WAIT_REPLY holds it back while an earlier one
 * is unreplied. A message that cannot be allocated is dropped; the watch
 * fires again on the next change. */
static void packet_notify(void *context, struct NotifyRequest *request)
{
    struct AfsplusArosHandler *handler = context;
    struct ExecBase *SysBase = handler->SysBase;
    struct NotifyMessage *message;

    if ((request->nr_Flags & NRF_SEND_SIGNAL) != 0)
    {
        if (request->nr_stuff.nr_Signal.nr_Task != NULL
            && request->nr_stuff.nr_Signal.nr_SignalNum < 32)
            Signal(request->nr_stuff.nr_Signal.nr_Task,
                1UL << request->nr_stuff.nr_Signal.nr_SignalNum);
        return;
    }
    if ((request->nr_Flags & NRF_SEND_MESSAGE) == 0)
        return;
    if ((request->nr_Flags & NRF_WAIT_REPLY) != 0
        && request->nr_MsgCount > 0)
    {
        /* The change is not dropped: it is owed, and sent when the
         * outstanding message comes back (the AROS RAM handler's rule). */
        request->nr_Flags |= NRF_MAGIC;
        return;
    }
    message = AllocMem(sizeof(*message), MEMF_PUBLIC | MEMF_CLEAR);
    if (message == NULL)
        return;
    message->nm_ExecMessage.mn_ReplyPort = handler->notify_port;
    message->nm_ExecMessage.mn_Length = sizeof(*message);
    message->nm_Class = NOTIFY_CLASS;
    message->nm_Code = NOTIFY_CODE;
    message->nm_NReq = request;
    request->nr_MsgCount++;
    handler->notify_outstanding++;
    PutMsg(request->nr_stuff.nr_Msg.nr_Port, &message->nm_ExecMessage);
}

/* Takes back replied NotifyMessages. After EndNotify the NotifyRequest is the
 * application's again and may be gone, so its count is touched only while
 * the request is still registered. */
static void collect_notify_replies(struct AfsplusArosHandler *handler)
{
    struct ExecBase *SysBase = handler->SysBase;
    struct NotifyMessage *message;

    if (handler->notify_port == NULL)
        return;
    while ((message = (struct NotifyMessage *)GetMsg(handler->notify_port))
        != NULL)
    {
        if (message->nm_Class != NOTIFY_CLASS
            || message->nm_Code != NOTIFY_CODE)
        {
            /* Not ours: its sender waits for a reply like anyone else. */
            ReplyMsg(&message->nm_ExecMessage);
            continue;
        }
        struct NotifyRequest *request = message->nm_NReq;
        uint32_t registered = afsplus_aros_packet_notify_registered(
            handler->packets, request);

        if (registered && request->nr_MsgCount > 0)
            request->nr_MsgCount--;
        if (handler->notify_outstanding > 0)
            handler->notify_outstanding--;
        FreeMem(message, sizeof(*message));
        /* A change that arrived while this message was out is sent now. */
        if (registered && (request->nr_Flags & NRF_MAGIC) != 0)
        {
            request->nr_Flags &= ~NRF_MAGIC;
            packet_notify(handler, request);
        }
    }
}

/* Longest DOS volume name the node buffer is created for. */
#define AFSPLUS_VOLUME_NAME_MAX 107

static void write_volume_node_name(struct DosList *node, const uint8_t *name,
    uint32_t name_length)
{
    memcpy(AROS_BSTR_ADDR(node->dol_Name), name, name_length);
    AROS_BSTR_setstrlen(node->dol_Name, name_length);
}

/* ACTION_RENAME_DISK, DOS side. PREPARE takes the DosList write lock without
 * waiting: the handler is the only task that can serve a lock holder that is
 * itself waiting on this volume, so blocking here could deadlock. A busy list
 * refuses the rename before the volume is touched. */
static int32_t packet_relabel(void *context, uint32_t phase,
    const uint8_t *name, uint32_t name_length)
{
    struct AfsplusArosHandler *handler = context;
    struct DosLibrary *DOSBase = handler->DOSBase;

    switch (phase)
    {
    case AFSPLUS_AROS_RELABEL_PREPARE:
        if (name_length == 0 || name_length > AFSPLUS_VOLUME_NAME_MAX)
            return ERROR_LINE_TOO_LONG;
        if (AttemptLockDosList(LDF_VOLUMES | LDF_WRITE) == NULL)
            return ERROR_OBJECT_IN_USE;
        return 0;
    case AFSPLUS_AROS_RELABEL_COMMIT:
        write_volume_node_name(handler->volume_node, name, name_length);
        UnLockDosList(LDF_VOLUMES | LDF_WRITE);
        return 0;
    default:
        UnLockDosList(LDF_VOLUMES | LDF_WRITE);
        return 0;
    }
}

static int32_t packet_minutes_west(void *context)
{
    struct AfsplusArosHandler *handler = context;
    return afsplus_aros_minutes_west(handler->SysBase, &handler->LocaleBase);
}

static int32_t packet_now(void *context, int64_t *unix_seconds,
    uint32_t *nanoseconds)
{
    struct AfsplusArosHandler *handler = context;
    struct DosLibrary *DOSBase = handler->DOSBase;
    struct DateStamp stamp;
    int64_t amiga_seconds;
    int64_t gmt_offset = 0;

    if (unix_seconds == NULL || nanoseconds == NULL)
        return ERROR_BAD_NUMBER;
    DateStamp(&stamp);
    if (stamp.ds_Days < 0 || stamp.ds_Minute < 0 || stamp.ds_Tick < 0)
        return ERROR_BAD_NUMBER;
    gmt_offset = (int64_t)packet_minutes_west(handler) * AFSPLUS_SECONDS_PER_MINUTE;
    amiga_seconds = (int64_t)stamp.ds_Days * AFSPLUS_SECONDS_PER_DAY
        + (int64_t)stamp.ds_Minute * AFSPLUS_SECONDS_PER_MINUTE
        + (int64_t)stamp.ds_Tick / AFSPLUS_TICKS_PER_SECOND;
    *unix_seconds = amiga_seconds + AFSPLUS_UNIX_TO_AMIGA_EPOCH
        + gmt_offset;
    *nanoseconds = (uint32_t)(stamp.ds_Tick % AFSPLUS_TICKS_PER_SECOND)
        * UINT32_C(20000000);
    return 0;
}

static uint32_t buffer_matches_mask(const struct AfsplusArosHandler *handler,
    const void *buffer, uint32_t length)
{
    uintptr_t first;
    uintptr_t last;
    uintptr_t alignment;

    if (!handler->use_dma_mask)
        return 1;
    if (buffer == NULL || length == 0)
        return 0;
    first = (uintptr_t)buffer;
    if (first > UINTPTR_MAX - (length - 1))
        return 0;
    last = first + length - 1;
    /* The clear low bits of the mask are an alignment and bind the start of
     * the buffer; the rest is the reach of the device's DMA and binds every
     * byte. Applied whole to the last byte, a mask of ...fffe refused every
     * buffer of even length. */
    alignment = (handler->dma_mask & (0 - handler->dma_mask)) - 1;
    return (first & ~handler->dma_mask) == 0
        && (last & ~(handler->dma_mask | alignment)) == 0;
}

static int32_t device_transfer(void *context, uint32_t command,
    uint64_t byte_offset, void *buffer, uint32_t length, uint32_t writing)
{
    struct AfsplusArosHandler *handler = context;
    struct ExecBase *SysBase = handler->SysBase;
    struct IOExtTD *request = handler->device_request;
    void *io_buffer = buffer;
    LONG result;

    if (handler->media_removed)
        return ERROR_NO_DISK;
    if (request == NULL || buffer == NULL || length == 0
        || command > UINT16_MAX
        || (writing && command != handler->write_command)
        || (!writing && command != handler->read_command))
        return ERROR_BAD_NUMBER;
    if (!buffer_matches_mask(handler, buffer, length))
    {
        if (handler->bounce == NULL)
            return ERROR_NO_FREE_STORE;
        /* A run the device cannot take where it lies goes through the
         * bounce buffer a piece at a time, in order. */
        if (length > handler->bounce_size)
        {
            uint32_t done = 0;

            while (done < length)
            {
                uint32_t piece = length - done < handler->bounce_size
                    ? length - done : handler->bounce_size;
                int32_t error = device_transfer(context, command,
                    byte_offset + done, (uint8_t *)buffer + done, piece,
                    writing);

                if (error != 0)
                    return error;
                done += piece;
            }
            return 0;
        }
        io_buffer = handler->bounce;
        if (writing)
            memcpy(io_buffer, buffer, length);
    }

    request->iotd_Req.io_Command = (UWORD)command;
    request->iotd_Req.io_Flags = 0;
    request->iotd_Req.io_Data = io_buffer;
    request->iotd_Req.io_Length = length;
    request->iotd_Req.io_Offset = (ULONG)byte_offset;
    request->iotd_Req.io_Actual = (ULONG)(byte_offset >> 32);
    result = DoIO((struct IORequest *)request);
    if (result != 0 || request->iotd_Req.io_Error != 0
        || request->iotd_Req.io_Actual != length)
        return ERROR_NOT_A_DOS_DISK;
    if (!writing && io_buffer != buffer)
        memcpy(buffer, io_buffer, length);
    return 0;
}

static int32_t device_sync(void *context)
{
    struct AfsplusArosHandler *handler = context;
    struct ExecBase *SysBase = handler->SysBase;
    struct IOExtTD *request = handler->device_request;
    LONG result;
    const struct Library *device;

    if (handler->media_removed)
        return ERROR_NO_DISK;
    if (request == NULL || request->iotd_Req.io_Device == NULL)
        return ERROR_BAD_NUMBER;
    device = &request->iotd_Req.io_Device->dd_Library;
    /* hostdisk 1.0 acknowledged UPDATE before queued writes, without a host
     * barrier. Do not interpret that legacy success as a durable commit. */
    if (device->lib_Node.ln_Name != NULL
        && strcmp(device->lib_Node.ln_Name, "hostdisk.device") == 0
        && (device->lib_Version < 1
            || (device->lib_Version == 1 && device->lib_Revision < 1)))
        return ERROR_ACTION_NOT_KNOWN;
    request->iotd_Req.io_Command = CMD_UPDATE;
    request->iotd_Req.io_Flags = 0;
    request->iotd_Req.io_Data = NULL;
    request->iotd_Req.io_Length = 0;
    request->iotd_Req.io_Offset = 0;
    request->iotd_Req.io_Actual = 0;
    result = DoIO((struct IORequest *)request);
    if (result == IOERR_NOCMD || request->iotd_Req.io_Error == IOERR_NOCMD)
        return ERROR_ACTION_NOT_KNOWN;
    return result == 0 && request->iotd_Req.io_Error == 0
        ? 0 : ERROR_NOT_A_DOS_DISK;
}

static uint32_t supports_command(const struct NSDeviceQueryResult *query,
    uint16_t command)
{
    const UWORD *commands;
    uint32_t index;

    if (query == NULL || query->SupportedCommands == NULL)
        return 0;
    commands = query->SupportedCommands;
    for (index = 0; index < AFSPLUS_MAX_NSD_COMMANDS; index++)
    {
        if (commands[index] == command)
            return 1;
        if (commands[index] == 0)
            return 0;
    }
    return 0;
}

static uint32_t probe_one_command(struct AfsplusArosHandler *handler,
    uint16_t command)
{
    struct ExecBase *SysBase = handler->SysBase;
    struct IOExtTD *request = handler->device_request;
    LONG result;

    request->iotd_Req.io_Command = command;
    request->iotd_Req.io_Flags = 0;
    request->iotd_Req.io_Data = NULL;
    request->iotd_Req.io_Length = 0;
    request->iotd_Req.io_Offset = 0;
    request->iotd_Req.io_Actual = 0;
    result = DoIO((struct IORequest *)request);
    return result != IOERR_NOCMD && request->iotd_Req.io_Error != IOERR_NOCMD;
}

static void probe_64bit_commands(struct AfsplusArosHandler *handler)
{
    struct ExecBase *SysBase = handler->SysBase;
    struct NSDeviceQueryResult query;
    struct IOExtTD *request = handler->device_request;
    uint32_t nsd_read;
    uint32_t nsd_write;
    LONG result;

    handler->read_command = CMD_READ;
    handler->write_command = CMD_WRITE;
    handler->supports_64bit_offsets = 0;

    memset(&query, 0, sizeof(query));
    request->iotd_Req.io_Command = NSCMD_DEVICEQUERY;
    request->iotd_Req.io_Flags = 0;
    request->iotd_Req.io_Data = &query;
    request->iotd_Req.io_Length = sizeof(query);
    request->iotd_Req.io_Offset = 0;
    request->iotd_Req.io_Actual = 0;
    result = DoIO((struct IORequest *)request);
    if (result == 0 && request->iotd_Req.io_Error == 0
        && query.DevQueryFormat == 0
        && query.SizeAvailable >= (ULONG)sizeof(query)
        && request->iotd_Req.io_Actual >= (ULONG)sizeof(query))
    {
        nsd_read = supports_command(&query, NSCMD_TD_READ64);
        nsd_write = supports_command(&query, NSCMD_TD_WRITE64);
        if (nsd_read && (handler->read_only || nsd_write))
        {
            handler->read_command = NSCMD_TD_READ64;
            handler->write_command = nsd_write ? NSCMD_TD_WRITE64 : 0;
            handler->supports_64bit_offsets = 1;
            return;
        }
    }

    if (probe_one_command(handler, TD_READ64)
        && (handler->read_only || probe_one_command(handler, TD_WRITE64)))
    {
        handler->read_command = TD_READ64;
        handler->write_command = handler->read_only ? 0 : TD_WRITE64;
        handler->supports_64bit_offsets = 1;
    }
}

static uint32_t device_is_write_protected(struct AfsplusArosHandler *handler)
{
    struct ExecBase *SysBase = handler->SysBase;
    struct IOExtTD *request = handler->device_request;

    request->iotd_Req.io_Command = TD_PROTSTATUS;
    request->iotd_Req.io_Flags = 0;
    request->iotd_Req.io_Data = NULL;
    request->iotd_Req.io_Length = 0;
    request->iotd_Req.io_Offset = 0;
    request->iotd_Req.io_Actual = 0;
    if (DoIO((struct IORequest *)request) != 0
        || request->iotd_Req.io_Error != 0)
        return 0;
    return request->iotd_Req.io_Actual != 0;
}

/* Workbench updates its disk icons from input.device media events. */
static void disk_event(struct AfsplusArosHandler *handler, UBYTE event_class)
{
    struct ExecBase *SysBase = handler->SysBase;
    struct MsgPort *port = CreateMsgPort();
    struct IOStdReq *io;
    struct InputEvent event = {0};

    if (port == NULL)
        return;
    io = (struct IOStdReq *)CreateIORequest(port, sizeof(*io));
    if (io != NULL)
    {
        if (OpenDevice((CONST_STRPTR)"input.device", 0, (struct IORequest *)io, 0) == 0)
        {
            event.ie_Class = event_class;
            io->io_Command = IND_WRITEEVENT;
            io->io_Data = &event;
            io->io_Length = sizeof(event);
            DoIO((struct IORequest *)io);
            CloseDevice((struct IORequest *)io);
        }
        DeleteIORequest((struct IORequest *)io);
    }
    DeleteMsgPort(port);
}

static int32_t require_media(struct AfsplusArosHandler *handler)
{
    struct ExecBase *SysBase = handler->SysBase;
    struct IOExtTD *request = handler->device_request;
    LONG result;

    request->iotd_Req.io_Command = TD_CHANGESTATE;
    request->iotd_Req.io_Flags = 0;
    request->iotd_Req.io_Data = NULL;
    request->iotd_Req.io_Length = 0;
    request->iotd_Req.io_Offset = 0;
    request->iotd_Req.io_Actual = 0;
    result = DoIO((struct IORequest *)request);
    if (result == IOERR_NOCMD
        || request->iotd_Req.io_Error == IOERR_NOCMD)
        return 0;
    if (result != 0 || request->iotd_Req.io_Error != 0)
        return ERROR_DEVICE_NOT_MOUNTED;
    return request->iotd_Req.io_Actual == 0 ? 0 : ERROR_NO_DISK;
}

/*
 * CACHE=AUTO: a machine with memory to spare reads its metadata from memory.
 * From 512 MiB, the cache is 1/256 of the machine's memory, 4 MiB on a
 * 1 GiB system and 64 MiB, the cap, from 16 GiB, unless the DOSDriver's
 * Buffers ask for more; below it, Buffers as given, as on the machines the
 * classic file systems were made for.
 */
#define AFSPLUS_CACHE_AUTO_MEMORY_MIN (UINT64_C(512) << 20)
#define AFSPLUS_CACHE_AUTO_BLOCKS_MAX UINT64_C(16384)

static uint32_t auto_cache_blocks(struct ExecBase *SysBase, uint32_t buffers)
{
    uint64_t total = (uint64_t)AvailMem(MEMF_TOTAL);
    uint64_t wanted;

    if (total < AFSPLUS_CACHE_AUTO_MEMORY_MIN)
        return buffers;
    wanted = total / 256 / AFSPLUS_AROS_ALPHA0_BLOCK_SIZE;
    if (wanted > AFSPLUS_CACHE_AUTO_BLOCKS_MAX)
        wanted = AFSPLUS_CACHE_AUTO_BLOCKS_MAX;
    return wanted > buffers ? (uint32_t)wanted : buffers;
}

/*
 * The delayed window holds little while it is open and peaks when it
 * commits: 283 KiB held against a peak of 3.1 MiB for a full window of 512
 * deletes, measured on the development host with the library's own heap
 * counters. A machine that cannot spare that peak takes a shorter window and
 * commits more often instead; below 64 changes the peak stops falling, so
 * that is the floor.
 *
 * The thresholds keep the peak near an eighth of the machine's memory: 512
 * from 32 MiB, which is every machine the qualified profiles run on, 128
 * from 8 MiB, and 64 below that. A 4 MiB 68000 machine therefore peaks at
 * about 880 KiB where it would have peaked at 3.1 MiB.
 */
#define AFSPLUS_WINDOW_FULL_MEMORY_MIN (UINT64_C(32) << 20)
#define AFSPLUS_WINDOW_HALF_MEMORY_MIN (UINT64_C(8) << 20)

static uint32_t auto_window_ops(struct ExecBase *SysBase)
{
    uint64_t total = (uint64_t)AvailMem(MEMF_TOTAL);

    if (total >= AFSPLUS_WINDOW_FULL_MEMORY_MIN)
        return 512;
    if (total >= AFSPLUS_WINDOW_HALF_MEMORY_MIN)
        return 128;
    return 64;
}

static int32_t setup_dma_bounce(struct AfsplusArosHandler *handler)
{
    struct ExecBase *SysBase = handler->SysBase;
    struct DosEnvec *environment = handler->environment;
    ULONG memory_flags = MEMF_PUBLIC | MEMF_CLEAR;

    if ((SIPTR)environment->de_TableSize >= DE_MAXTRANSFER
        && environment->de_MaxTransfer != 0
        && environment->de_MaxTransfer < AFSPLUS_AROS_ALPHA0_BLOCK_SIZE)
        return ERROR_OBJECT_TOO_LARGE;
    if ((SIPTR)environment->de_TableSize < DE_MASK
        || environment->de_Mask == 0)
        return 0;

    handler->use_dma_mask = 1;
    handler->dma_mask = (uintptr_t)environment->de_Mask;
#if UINTPTR_MAX > 0xFFFFFFFFu
    /*
     * A mask with no bit above 31 is a 32-bit Amiga value, such as the
     * 0x7ffffffe that partition.library gives a GPT partition: on a 64-bit
     * system it constrains the low word, alignment and all, and says nothing
     * of the rest. PFS3 and SFS test the low word the same way. Every
     * allocation of a hosted or Apple Silicon AROS lies above 4 GiB, and a
     * boot partition refused them all.
     */
    if ((handler->dma_mask >> 32) == 0)
        handler->dma_mask |= ~(uintptr_t)0xFFFFFFFFu;
#endif
    handler->bounce_size = AFSPLUS_AROS_ALPHA0_BLOCK_SIZE;
    if ((SIPTR)environment->de_TableSize >= DE_BUFMEMTYPE)
        memory_flags |= (ULONG)environment->de_BufMemType;
    handler->bounce = AllocMem(handler->bounce_size, memory_flags);
    if (handler->bounce != NULL
        && buffer_matches_mask(handler, handler->bounce, handler->bounce_size))
        return 0;
    /* Failure only: the two refusals share one error number, and the mount
     * message names the stage but not which one it was. */
    bug("[AFSPLUS] dma-bounce refused: de_Mask=0x%lx mask=0x%lx "
        "flags=0x%lx size=%lu bounce=%p\n",
        (unsigned long)environment->de_Mask,
        (unsigned long)handler->dma_mask, (unsigned long)memory_flags,
        (unsigned long)handler->bounce_size, handler->bounce);
    return ERROR_NO_FREE_STORE;
}

static int32_t open_device(struct AfsplusArosHandler *handler)
{
    struct ExecBase *SysBase = handler->SysBase;
    struct FileSysStartupMsg *startup = handler->startup;

    /* Exec OpenDevice accepts a native-width unit. Hosted devices also use
     * it for a path pointer, so neither reject nor truncate its high bits. */
    set_startup_stage(handler, "device-port");
    handler->device_port = CreateMsgPort();
    if (handler->device_port == NULL)
        return ERROR_NO_FREE_STORE;
    set_startup_stage(handler, "device-request");
    handler->device_request = (struct IOExtTD *)CreateIORequest(
        handler->device_port, sizeof(struct IOExtTD));
    if (handler->device_request == NULL)
        return ERROR_NO_FREE_STORE;
    set_startup_stage(handler, "open-device");
    if (OpenDevice(AROS_BSTR_ADDR(startup->fssm_Device),
            (IPTR)startup->fssm_Unit,
            (struct IORequest *)handler->device_request,
            startup->fssm_Flags) != 0)
        return ERROR_DEVICE_NOT_MOUNTED;
    handler->device_open = 1;
    set_startup_stage(handler, "media-state");
    return require_media(handler);
}

/*
 * The most blocks one device request carries: the DOSDriver's MaxTransfer,
 * in whole blocks, and never more than AFSPLUS_MAX_TRANSFER_BLOCKS, which
 * also stands when the DOSDriver names none. setup_dma_bounce has refused a
 * MaxTransfer below one block.
 */
#define AFSPLUS_MAX_TRANSFER_BLOCKS UINT32_C(256)

static uint32_t max_transfer_blocks(const struct DosEnvec *environment)
{
    uint64_t blocks = AFSPLUS_MAX_TRANSFER_BLOCKS;

    if ((SIPTR)environment->de_TableSize >= DE_MAXTRANSFER
        && environment->de_MaxTransfer != 0
        && (uint64_t)environment->de_MaxTransfer
            / AFSPLUS_AROS_ALPHA0_BLOCK_SIZE < blocks)
        blocks = (uint64_t)environment->de_MaxTransfer
            / AFSPLUS_AROS_ALPHA0_BLOCK_SIZE;
    return blocks != 0 ? (uint32_t)blocks : 1;
}

static int32_t prepare_filesystem(struct AfsplusArosHandler *handler)
{
    struct ExecBase *SysBase = handler->SysBase;
    struct AfsplusArosTrackdiskConfig trackdisk_config;
    struct DosEnvec *environment = handler->environment;
    uint64_t partition_start;
    uint64_t partition_length;
    uint64_t physical_block_size;
    int32_t error;

    /* Hosted debug macros use SysBase; the native bug() implementation does not. */
    (void)SysBase;

    set_startup_stage(handler, "geometry-fields");
    if ((SIPTR)environment->de_TableSize < DE_HIGHCYL
        || (SIPTR)environment->de_SizeBlock <= 0
        || (SIPTR)environment->de_Surfaces <= 0
        || (SIPTR)environment->de_BlocksPerTrack <= 0
        || (SIPTR)environment->de_LowCyl < 0
        || (SIPTR)environment->de_HighCyl < 0)
        return ERROR_BAD_NUMBER;
    set_startup_stage(handler, "geometry-bounds");
    error = afsplus_aros_trackdisk_geometry(
        (uint64_t)environment->de_LowCyl,
        (uint64_t)environment->de_HighCyl,
        (uint64_t)environment->de_Surfaces,
        (uint64_t)environment->de_BlocksPerTrack,
        (uint64_t)environment->de_SizeBlock,
        &partition_start, &partition_length);
    if (error != 0)
        return error;
    physical_block_size = (uint64_t)environment->de_SizeBlock * 4;
    if (physical_block_size > UINT32_MAX)
        return ERROR_OBJECT_TOO_LARGE;

    set_startup_stage(handler, "dma-bounce");
    error = setup_dma_bounce(handler);
    if (error != 0)
        return error;
    handler->read_only = device_is_write_protected(handler);
    probe_64bit_commands(handler);

    memset(&trackdisk_config, 0, sizeof(trackdisk_config));
    trackdisk_config.abi_version = AFSPLUS_AROS_TRACKDISK_ABI_VERSION;
    trackdisk_config.struct_size = sizeof(trackdisk_config);
    trackdisk_config.context = handler;
    trackdisk_config.transfer = device_transfer;
    trackdisk_config.sync = handler->read_only ? NULL : device_sync;
    trackdisk_config.partition_start_bytes = partition_start;
    trackdisk_config.partition_length_bytes = partition_length;
    trackdisk_config.device_block_size = (uint32_t)physical_block_size;
    trackdisk_config.logical_block_size = AFSPLUS_AROS_ALPHA0_BLOCK_SIZE;
    trackdisk_config.read_command = handler->read_command;
    trackdisk_config.write_command = handler->write_command;
    trackdisk_config.supports_64bit_offsets =
        handler->supports_64bit_offsets;
    trackdisk_config.read_only = handler->read_only;
    trackdisk_config.max_transfer_blocks = max_transfer_blocks(environment);
    set_startup_stage(handler, "trackdisk-adapter");
    error = afsplus_aros_trackdisk_init(&trackdisk_config,
        &handler->trackdisk, &handler->device);
    if (error != 0)
        return error;

    /* The DOSDriver Control string, the only place a mountlist can name a
     * policy. A string this handler does not understand fails the mount:
     * one that looks applied and is not would be worse than none. */
    set_startup_stage(handler, "control-string");
    {
        struct AfsplusArosControl control;
        const char *text = NULL;
        uint32_t length = 0;
        uint32_t result;

        if ((SIPTR)handler->environment->de_TableSize >= DE_CONTROL
            && handler->environment->de_Control != 0)
        {
            BSTR value = (BSTR)handler->environment->de_Control;

            text = (const char *)AROS_BSTR_ADDR(value);
#ifdef AROS_FAST_BSTR
            length = (uint32_t)strlen(text);
#else
            length = (uint32_t)AROS_BSTR_strlen(value);
#endif
        }
        result = afsplus_control_parse(text, length, &control);
        if (result != AFSPLUS_CONTROL_OK)
        {
            bug("[AFSPLUS] Control string refused (reason %u): %s\n",
                (unsigned)result, text != NULL ? text : "");
            return ERROR_BAD_NUMBER;
        }
        handler->mount_flags = control.mount_flags;
        handler->name_encoding = control.name_encoding;
        handler->trace_capacity = control.trace_events;
        handler->commit_seconds = control.commit_seconds;
        handler->commit_named = control.commit_named;
        handler->cache_auto = control.cache_auto;
        handler->snapshot_max_edit_records = control.snapshot_max_edit_records;
        handler->snapshot_max_views = control.snapshot_max_views;
        handler->snapshot_reclaim_records = control.snapshot_reclaim_records;
        handler->format_snapshots = control.format_snapshots;
        handler->backup_policy = control.backup_policy;
        handler->restore_policy = control.restore_policy;
    }

    return 0;
}

/* Mount/publish only; the packet context and device survive a FORMAT. */
static int32_t mount_volume(struct AfsplusArosHandler *handler)
{
    uint8_t volume_name[AFSPLUS_VOLUME_NAME_MAX];
    uint32_t volume_name_length = 0;
    struct AfsplusArosMountConfig mount_config;
    struct AfsplusArosDiskInfo disk_info;
    struct ExecBase *SysBase = handler->SysBase;
    struct DosLibrary *DOSBase = handler->DOSBase;
    struct DateStamp now;
    int32_t error;

    memset(&mount_config, 0, sizeof(mount_config));
    mount_config.abi_version = AFSPLUS_AROS_ABI_VERSION;
    mount_config.struct_size = sizeof(mount_config);
    mount_config.mount_mode = handler->read_only
        ? AFSPLUS_AROS_MOUNT_READ_ONLY : AFSPLUS_AROS_MOUNT_READ_WRITE;
    mount_config.name_encoding = handler->name_encoding;
    mount_config.flags = handler->mount_flags;
    mount_config.snapshot_max_edit_records = handler->snapshot_max_edit_records;
    mount_config.snapshot_max_views = handler->snapshot_max_views;
    mount_config.snapshot_reclaim_records = handler->snapshot_reclaim_records;
    /* No name: the volume is named after its committed label, so a renamed
     * volume comes back under its new name. */
    mount_config.volume_name = NULL;
    mount_config.volume_name_length = 0;
    mount_config.max_file_handles = 1024;
    mount_config.max_locks = 1024;
    mount_config.max_file_info_name_bytes = 107;
    set_startup_stage(handler, "rust-mount");
#if defined(AFSPLUS_AROS_DIAGNOSTIC_STOP_BEFORE_RUST_MOUNT)
    return ERROR_NOT_IMPLEMENTED;
#endif
    error = afsplus_aros_mount(&handler->device, &mount_config,
        &handler->filesystem);
    if (error != 0)
        return error;

    /* The ring exists before the sink can write into it, and the sink is
     * attached only once both are ready. A mount that asked for tracing and
     * cannot have it fails rather than running untraced: the caller asked. */
    if (handler->trace_capacity != 0)
    {
        struct afsp_trace_sink sink;

        set_startup_stage(handler, "trace-ring");
        if (handler->trace_ring == NULL)
            handler->trace_ring = AllocMem(
            (ULONG)handler->trace_capacity * sizeof(*handler->trace_ring),
            MEMF_PUBLIC | MEMF_CLEAR);
        if (handler->trace_ring == NULL)
            return ERROR_NO_FREE_STORE;
        memset(&sink, 0, sizeof(sink));
        sink.emit = afsplus_aros_trace_emit;
        sink.ctx = handler;
        sink.category_mask = UINT64_MAX;
        error = afsplus_aros_set_trace_sink(handler->filesystem, &sink);
        if (error != 0)
            return error;
    }

    /* The DOSDriver's Buffers become the read cache, in device blocks, as
     * the classic file systems take them; AddBuffers resizes it later
     * (ACTION_MORE_CACHE). */
    set_startup_stage(handler, "read-cache");
    {
        uint32_t granted = 0;
        uint32_t buffers = (SIPTR)handler->environment->de_TableSize
                >= DE_NUMBUFFERS
                && (SIPTR)handler->environment->de_NumBuffers > 0
            ? (uint32_t)handler->environment->de_NumBuffers : 0;

        if (handler->cache_auto)
            buffers = auto_cache_blocks(SysBase, buffers);

        error = afsplus_aros_set_cache_blocks(handler->filesystem, buffers,
            &granted);
        if (error != 0)
            return error;
    }

    /* The delayed window's bound comes from the same memory profile: what
     * the window holds is small, what its commit peaks at is not. */
    set_startup_stage(handler, "window-bound");
    {
        uint32_t taken = 0;

        error = afsplus_aros_set_window_ops(handler->filesystem,
            auto_window_ops(SysBase), &taken);
        if (error != 0)
            return error;
    }

    set_startup_stage(handler, "disk-info");
    error = afsplus_aros_disk_info(handler->filesystem, &disk_info);
    if (error != 0)
        return error;
    set_startup_stage(handler, "volume-entry");
    /* Locks carry a pointer to this node, so ACTION_RENAME_DISK renames it
     * in place. MakeDosEntry sizes the name buffer for the name it is given:
     * create the node with the longest name a rename may bring, then write
     * the mount-time name into that buffer. */
    {
        char longest[AFSPLUS_VOLUME_NAME_MAX + 1];

        memset(longest, 'x', AFSPLUS_VOLUME_NAME_MAX);
        longest[AFSPLUS_VOLUME_NAME_MAX] = 0;
        handler->volume_node = MakeDosEntry((STRPTR)longest, DLT_VOLUME);
    }
    if (handler->volume_node == NULL)
        return ERROR_NO_FREE_STORE;
    /* The DOS volume name is the label. A volume without a usable label
     * answers to the name of its device node instead. */
    if (afsplus_aros_volume_label(handler->filesystem, volume_name,
            sizeof(volume_name), &volume_name_length) != 0
        || volume_name_length == 0
        || volume_name_length > sizeof(volume_name))
    {
        const uint8_t *device_name = (const uint8_t *)AROS_BSTR_ADDR(
            handler->device_node->dol_Name);

#ifdef AROS_FAST_BSTR
        volume_name_length = 0;
        while (volume_name_length < sizeof(volume_name)
            && device_name[volume_name_length] != 0)
            volume_name_length++;
#else
        /* A length-prefixed BSTR is not required to carry a terminator. */
        volume_name_length = device_name[-1];
        if (volume_name_length > sizeof(volume_name))
            volume_name_length = sizeof(volume_name);
#endif
        memcpy(volume_name, device_name, volume_name_length);
    }
    write_volume_node_name(handler->volume_node, volume_name,
        volume_name_length);
    handler->volume_node->dol_Task = handler->handler_port;
    handler->volume_node->dol_misc.dol_volume.dol_DiskType =
        (ULONG)disk_info.disk_type;
    DateStamp(&now);
    handler->volume_node->dol_misc.dol_volume.dol_VolumeDate = now;
    set_startup_stage(handler, "volume-register");
    if (!AddDosEntry(handler->volume_node))
        return IoErr() != 0 ? (int32_t)IoErr() : ERROR_OBJECT_EXISTS;
    handler->volume_registered = 1;

    return 0;
}

/* Consumes the old mount even on a flush error (the FFI unmount contract).
 * No old filesystem instance may survive a write of new format metadata. */
static int32_t detach_volume(struct AfsplusArosHandler *handler)
{
    struct DosLibrary *DOSBase = handler->DOSBase;
    int32_t error = 0;

    handler->commit_delayed = 0;
    handler->commit_pending = 0;
    handler->commit_retry = 0;
    handler->commit_late = 0;
    if (handler->volume_registered)
    {
        RemDosEntry(handler->volume_node);
        handler->volume_registered = 0;
    }
    if (handler->volume_node != NULL)
    {
        FreeDosEntry(handler->volume_node);
        handler->volume_node = NULL;
    }
    if (handler->filesystem != NULL)
    {
        if (handler->trace_ring != NULL)
            (void)afsplus_aros_set_trace_sink(handler->filesystem, NULL);
        error = afsplus_aros_unmount(handler->filesystem);
        handler->filesystem = NULL;
    }
    return error;
}

static int32_t packet_format(void *context, const uint8_t *name,
    uint32_t name_length, uint32_t dos_type,
    struct AfsplusAros **filesystem, BPTR *volume_node)
{
    struct AfsplusArosHandler *handler = context;
    uint8_t uuid[16];
    int64_t seconds;
    uint32_t nanoseconds;
    int32_t error, mounted;
    unsigned i;
    /* Supplied by the boot libc on native builds, stdc on hosted builds. */
    extern void arc4random_buf(void *buffer, size_t length);

    if (dos_type != UINT32_C(0x4146532b))
        return ERROR_ACTION_NOT_KNOWN;
    if (handler->read_only || device_is_write_protected(handler))
        return ERROR_DISK_WRITE_PROTECTED;
    /* Invalid labels must not even flush/unmount the existing filesystem. */
    error = afsplus_aros_validate_format_label(handler->name_encoding,
        name, name_length);
    if (error != 0)
        return error;
    error = packet_now(handler, &seconds, &nanoseconds);
    if (error != 0)
        return error;
    arc4random_buf(uuid, sizeof(uuid));
    /* Include wall time as well as the boot libc's per-process seed. */
    for (i = 0; i < 8; ++i)
        uuid[i] ^= (uint8_t)((uint64_t)seconds >> (8 * i));
    uuid[6] = (uuid[6] & 15) | 64;
    uuid[8] = (uuid[8] & 63) | 128;

    error = detach_volume(handler);
    if (error == 0)
    {
        error = afsplus_aros_format(&handler->device, handler->name_encoding,
            name, name_length, uuid, seconds, nanoseconds,
            handler->format_snapshots ? AFSPLUS_AROS_FORMAT_SNAPSHOTS : 0);
        if (error != 0)
        {
            /* Formatting is not atomic. An old checkpoint could survive
             * partial writes; do not mistake that for a mountable old volume. */
            *filesystem = NULL;
            *volume_node = BNULL;
            report_commit_policy(handler);
            return error;
        }
    }
    /* Remount after success, or recover the unchanged old volume if unmount
     * failed before the formatter was called. */
    mounted = mount_volume(handler);
    if (mounted != 0)
    {
        (void)detach_volume(handler);
        if (error == 0)
            error = mounted;
    }
    else if (handler->commit_seconds != 0)
    {
        if (handler->timer_open)
        {
            int32_t policy = apply_commit_policy(handler);
            if (error == 0 && (policy != ERROR_ACTION_NOT_KNOWN
                || handler->commit_named))
                error = policy;
        }
        else
            handler->commit_retry = AFSPLUS_AROS_COMMIT_RETRY;
    }
    *filesystem = handler->filesystem;
    *volume_node = handler->volume_node == NULL ? BNULL : MKBADDR(handler->volume_node);
    report_commit_policy(handler);
    return error;
}

/* Each historical packet checks the sender's current host authority. */
static int32_t packet_authorize_policy(void *context, const struct DosPacket *packet, uint32_t policy)
{
    struct AfsplusArosHandler *handler = context;
    struct ExecBase *SysBase = handler->SysBase;
    return afsplus_aros_authorize_policy(SysBase, packet, policy);
}

static int32_t packet_authorize_backup(void *context, const struct DosPacket *packet)
{ return packet_authorize_policy(context, packet, ((struct AfsplusArosHandler *)context)->backup_policy); }
static int32_t packet_authorize_restore(void *context, const struct DosPacket *packet)
{ return packet_authorize_policy(context, packet, ((struct AfsplusArosHandler *)context)->restore_policy); }

static int32_t setup_filesystem(struct AfsplusArosHandler *handler)
{
    struct AfsplusArosPacketConfig packet_config;
    struct ExecBase *SysBase = handler->SysBase;
    int32_t error = prepare_filesystem(handler);

    if (error != 0)
        return error;
    error = mount_volume(handler);
    if (error != 0 && error != ERROR_NOT_A_DOS_DISK)
        return error;
    if (error != 0)
    {
        (void)detach_volume(handler);
        set_startup_stage(handler, "not-dos-media");
    }
    memset(&packet_config, 0, sizeof(packet_config));
    packet_config.abi_version = AFSPLUS_AROS_PACKET_ABI_VERSION;
    packet_config.struct_size = sizeof(packet_config);
    packet_config.filesystem = handler->filesystem;
    packet_config.handler_port = handler->handler_port;
    packet_config.volume_node = MKBADDR(handler->volume_node);
    packet_config.callback_context = handler;
    packet_config.allocate = packet_allocate;
    packet_config.free = packet_free;
    packet_config.now = packet_now;
    packet_config.minutes_west = packet_minutes_west;
    packet_config.authorize_backup = packet_authorize_backup;
    packet_config.authorize_restore = packet_authorize_restore;
    handler->notify_port = CreateMsgPort();
    if (handler->notify_port == NULL)
        return ERROR_NO_FREE_STORE;
    packet_config.notify = packet_notify;
    packet_config.relabel = packet_relabel;
    packet_config.format = packet_format;
    if (handler->trace_capacity != 0)
        packet_config.trace_take = packet_trace_take;
    open_wait_timer(handler);
    if (handler->timer_open)
        packet_config.complete = packet_complete;
    /* Delayed commit needs the timer that wakes the handler to commit. A
     * mount that has no timer yet stays SYNC, which is right and only
     * slower, and asks for the timer again while it serves packets. A
     * Control string that named a delay wants to be told instead, so it
     * fails the mount rather than look applied; a boot-scan mount has no
     * Control string, so the default and the retry are what it gets. A
     * volume whose format cannot delay is refused once and never retried. */
    set_startup_stage(handler, "commit-policy");
    if (handler->filesystem != NULL && handler->commit_seconds != 0)
    {
        if (!handler->timer_open)
        {
            if (handler->commit_named)
                return ERROR_NO_FREE_STORE;
            handler->commit_retry = AFSPLUS_AROS_COMMIT_RETRY;
        }
        else
        {
            error = apply_commit_policy(handler);
            if (error == ERROR_ACTION_NOT_KNOWN && !handler->commit_named)
                error = 0;
            if (error != 0)
                return error;
        }
    }
    set_startup_stage(handler, "packet-context");
    error = afsplus_aros_packet_create(&packet_config, &handler->packets);
    if (error == 0)
    {
        report_commit_policy(handler);
        set_startup_stage(handler, "ready");
    }
    return error;
}

static void cleanup_handler(struct AfsplusArosHandler *handler)
{
    struct ExecBase *SysBase;
    struct DosLibrary *DOSBase;

    if (handler == NULL)
        return;
    SysBase = handler->SysBase;
    DOSBase = handler->DOSBase;

    afsplus_aros_startup_trace(SysBase, UINT32_C(0x60000001));
    if (handler->packets != NULL)
    {
        (void)afsplus_aros_packet_destroy(handler->packets);
        handler->packets = NULL;
    }
    close_shutdown(handler);
    close_wait_timer(handler);
    /* A NotifyMessage can stay out for good: EndNotify takes back only the
     * messages still queued at the application, and one already fetched by
     * an application that crashed or never replies is never returned.
     * Refusing to die for it would make the volume undismountable, and
     * deleting the port would let a late ReplyMsg write into freed memory.
     * So the port, its signal bit and the message are left behind on
     * purpose in that case; they cost a few dozen bytes once. */
    collect_notify_replies(handler);
    if (handler->notify_port != NULL)
    {
        if (handler->notify_outstanding == 0)
            DeleteMsgPort(handler->notify_port);
        else
            /* The port outlives this task: a late reply must queue without
             * signalling a task that no longer exists. */
            handler->notify_port->mp_Flags = PA_IGNORE;
        handler->notify_port = NULL;
    }
    afsplus_aros_startup_trace(SysBase, UINT32_C(0x60000002));
    if (handler->volume_registered)
    {
        RemDosEntry(handler->volume_node);
        handler->volume_registered = 0;
    }
    afsplus_aros_startup_trace(SysBase, UINT32_C(0x60000003));
    if (handler->volume_node != NULL)
    {
        FreeDosEntry(handler->volume_node);
        handler->volume_node = NULL;
    }
    afsplus_aros_startup_trace(SysBase, UINT32_C(0x60000004));
    if (handler->filesystem != NULL)
    {
        /* Detached before the ring goes: the library must not hold a
         * callback into memory this is about to free. */
        if (handler->trace_ring != NULL)
            (void)afsplus_aros_set_trace_sink(handler->filesystem, NULL);
        (void)afsplus_aros_unmount(handler->filesystem);
        handler->filesystem = NULL;
    }
    if (handler->trace_ring != NULL)
    {
        FreeMem(handler->trace_ring,
            (ULONG)handler->trace_capacity * sizeof(*handler->trace_ring));
        handler->trace_ring = NULL;
    }
    afsplus_aros_startup_trace(SysBase, UINT32_C(0x60000005));
    if (handler->device_open)
    {
        CloseDevice((struct IORequest *)handler->device_request);
        handler->device_open = 0;
    }
    if (handler->device_request != NULL)
        DeleteIORequest((struct IORequest *)handler->device_request);
    if (handler->device_port != NULL)
        DeleteMsgPort(handler->device_port);
    if (handler->bounce != NULL)
        FreeMem(handler->bounce, handler->bounce_size);
    afsplus_aros_startup_trace(SysBase, UINT32_C(0x60000006));
    if (handler->device_node != NULL)
    {
        if (handler->device_node->dol_Task == handler->handler_port)
            handler->device_node->dol_Task = NULL;
    }
    if (handler->LocaleBase != NULL)
        CloseLibrary((struct Library *)handler->LocaleBase);
    if (handler->DOSBase != NULL)
        CloseLibrary((struct Library *)handler->DOSBase);
    afsplus_aros_startup_trace(SysBase, UINT32_C(0x60000007));
    /* A shutdown that began while the volume was being unmounted waits for
     * the writes above. */
    if (handler->shutdown_waiter != NULL)
        Signal(handler->shutdown_waiter, SIGF_SINGLE);
    FreeMem(handler, sizeof(*handler));

    (void)DOSBase;
}

/* Rust panic text, one line, to the debug console; the abort follows. */
static struct ExecBase *panic_log_sysbase;

static void panic_log(const uint8_t *line)
{
    struct ExecBase *SysBase = panic_log_sysbase;

    if (SysBase != NULL)
        bug("%s\n", (const char *)line);
}

static struct AfsplusArosHandler *initialize_handler(struct ExecBase *SysBase,
    struct Process *process, struct DosPacket *startup_packet, int32_t *error)
{
    struct AfsplusArosHandler *handler;
    struct FileSysStartupMsg *startup;

    handler = AllocMem(sizeof(*handler), MEMF_PUBLIC | MEMF_CLEAR);
    if (handler == NULL)
    {
        *error = ERROR_NO_FREE_STORE;
        return NULL;
    }
    handler->SysBase = SysBase;
    panic_log_sysbase = SysBase;
    (void)afsplus_aros_install_panic_log(panic_log);
    set_startup_stage(handler, "startup-message");
    handler->process = process;
    handler->handler_port = &process->pr_MsgPort;
    handler->device_node = (struct DosList *)BADDR(startup_packet->dp_Arg3);
    startup = (struct FileSysStartupMsg *)BADDR(startup_packet->dp_Arg2);
    handler->startup = startup;
    if (handler->device_node == NULL || startup == NULL
        || startup->fssm_Device == BNULL || startup->fssm_Environ == BNULL)
    {
        *error = ERROR_BAD_NUMBER;
        return handler;
    }
    handler->environment = (struct DosEnvec *)BADDR(startup->fssm_Environ);
    if (handler->environment == NULL)
    {
        *error = ERROR_BAD_NUMBER;
        return handler;
    }

    set_startup_stage(handler, "dos-library");
    handler->DOSBase = (struct DosLibrary *)TaggedOpenLibrary(TAGGEDOPEN_DOS);
    if (handler->DOSBase == NULL)
    {
        *error = ERROR_NO_FREE_STORE;
        return handler;
    }

    *error = open_device(handler);
    if (*error == 0)
        *error = setup_filesystem(handler);
    return handler;
}

/* Answers what is still queued on a port nobody will serve again. */
static void refuse_queued_packets(struct ExecBase *SysBase,
    struct MsgPort *port)
{
    struct Message *message;

    while ((message = GetMsg(port)) != NULL)
    {
        struct DosPacket *packet =
            (struct DosPacket *)message->mn_Node.ln_Name;

        if (packet == NULL)
            continue;
        packet->dp_Res1 = DOSFALSE;
        packet->dp_Res2 = ERROR_DEVICE_NOT_MOUNTED;
        reply_packet(port, SysBase, packet);
    }
}

/*
 * The trace sink, from a target.
 *
 * The core hands every recorded event to a callback that runs inside a
 * filesystem operation on this task; it may not block, call back into the
 * library or unwind. So it does one thing: it copies the event into a ring
 * this handler preallocated, and counts what it had to drop. A tool drains
 * the ring through the extension packet, which runs between operations.
 *
 * The event's timestamp is filled here. The core has no clock, so it leaves
 * the field zero; the handler has one, and a stamp taken when the event is
 * recorded is the closest a caller can get. It costs a DateStamp per event,
 * which is why the ring exists only when the mount asked for it.
 */
void afsplus_aros_trace_emit(void *context,
    const struct afsp_trace_event *event)
{
    struct AfsplusArosHandler *handler = context;
    struct afsp_trace_event *slot;
    int64_t seconds = 0;
    uint32_t nanoseconds = 0;

    if (handler->trace_ring == NULL || handler->trace_capacity == 0)
        return;
    if (handler->trace_count == handler->trace_capacity)
    {
        /* The oldest event goes: a tool that came late wants what the
         * filesystem did last, and the count says what it missed. */
        handler->trace_dropped++;
        handler->trace_next = (handler->trace_next + 1)
            % handler->trace_capacity;
        handler->trace_count--;
    }
    slot = &handler->trace_ring[(handler->trace_next + handler->trace_count)
        % handler->trace_capacity];
    *slot = *event;
    if (packet_now(handler, &seconds, &nanoseconds) == 0)
        slot->timestamp = (uint64_t)seconds * UINT64_C(1000000000)
            + nanoseconds;
    handler->trace_count++;
}

/* Takes up to capacity events, oldest first, and says how many the ring has
 * dropped since the mount. */
uint32_t afsplus_aros_trace_take(struct AfsplusArosHandler *handler,
    struct afsp_trace_event *events, uint32_t capacity, uint64_t *dropped)
{
    uint32_t taken = 0;

    *dropped = handler->trace_dropped;
    while (taken < capacity && handler->trace_count != 0)
    {
        events[taken++] = handler->trace_ring[handler->trace_next];
        handler->trace_next = (handler->trace_next + 1)
            % handler->trace_capacity;
        handler->trace_count--;
    }
    return taken;
}

/* The life of an instance that found its medium claimed: see
 * afsplus_claim.h. A packet is not touched again once it has been forwarded;
 * it belongs to the other instance then. The forwarder ends with the
 * instance it serves, after answering what is still queued. */
static LONG forward_to_claimed_instance(struct ExecBase *SysBase,
    struct MsgPort *port, const char *claim_name, uint64_t generation)
{
    struct Task *self = FindTask(NULL);
    struct Message *message;
    uint32_t serving;

    /* Enrolled so that the instance wakes this task when it goes. The answer
     * says whether that instance is still there, slot or no slot. */
    serving = afsplus_claim_enroll(SysBase, claim_name, generation, self, 1);
    while (serving)
    {
        Wait((1UL << port->mp_SigBit) | AFSPLUS_CLAIM_WAKE_SIGNAL);
        /* Woken by the instance's release, or by a packet: either way the
         * instance it serves may be gone. */
        serving = afsplus_claim_enroll(SysBase, claim_name, generation, self,
            1);
        while (serving && (message = GetMsg(port)) != NULL)
        {
            struct DosPacket *packet =
                (struct DosPacket *)message->mn_Node.ln_Name;

            if (packet == NULL)
                continue;
            uint32_t forwarded;
            do
            {
                forwarded = afsplus_claim_forward(SysBase, claim_name,
                    generation, message);
                if (forwarded == AFSPLUS_CLAIM_RETRY)
                    afsplus_claim_yield(SysBase);
            } while (forwarded == AFSPLUS_CLAIM_RETRY);
            if (forwarded != AFSPLUS_CLAIM_SENT)
            {
                packet->dp_Res1 = DOSFALSE;
                packet->dp_Res2 = ERROR_DEVICE_NOT_MOUNTED;
                reply_packet(port, SysBase, packet);
                serving = 0;
            }
        }
    }
    (void)afsplus_claim_enroll(SysBase, claim_name, generation, self, 0);
    refuse_queued_packets(SysBase, port);
    return RETURN_OK;
}

/*
 * A handler that cannot open a library must fail its mount, not hang.
 *
 * The generated entry opens the libraries this module was linked against
 * before it calls handler(). autoinit reports a failure through
 * ___showerror(), which for a process without a console is a requester that
 * waits for a click, and the entry then returned without ever answering the
 * startup packet: the task that made the first access waited for ever,
 * behind a requester or not. This definition replaces autoinit's for the
 * module, since the module's objects are linked before the archive, and
 * writes to the debug log. afsplus-handler-autolibs.patch makes the entry
 * call afsplus_aros_refuse_startup() when the libraries or the init set
 * failed.
 */
/*
 * stdc.library is optional to this handler, and posixc.library and
 * stdcio.library are not linked (afsplus_bootposix.c). Rust's standard
 * library refers to all three, but while it runs the handler calls none of
 * them: its allocator and HashMap seeds are afsplus_bootlibc.c, and it takes
 * time and files from its packets. A boot volume's handler cannot open them
 * anyway: they need dos.library to start, and dos.library waits for the boot
 * volume. A negative requirement tells autoinit to open stdc when it can and
 * to start without it otherwise.
 */
const LONG __aros_libreq_StdCBase = -1;

void ___showerror(struct ExecBase *SysBase, const char *format, ...)
{
    va_list arguments;

    (void)SysBase;
    va_start(arguments, format);
    bug("[AFSPLUS] startup: ");
    vkprintf(format, arguments);
    bug("\n");
    va_end(arguments);
}

LONG afsplus_aros_refuse_startup(struct ExecBase *SysBase)
{
    struct Process *process = (struct Process *)FindTask(NULL);
    struct MsgPort *port = &process->pr_MsgPort;
    struct Message *message;
    struct DosPacket *packet;

    WaitPort(port);
    message = GetMsg(port);
    if (message == NULL || message->mn_Node.ln_Name == NULL)
        return RETURN_FAIL;
    packet = (struct DosPacket *)message->mn_Node.ln_Name;
    packet->dp_Res1 = DOSFALSE;
    packet->dp_Res2 = ERROR_INVALID_RESIDENT_LIBRARY;
    reply_packet(port, SysBase, packet);
    return RETURN_FAIL;
}

/* *death receives a received ACTION_DIE, for handler() to answer last. */
static LONG handler_main(struct ExecBase *SysBase, struct DosPacket **death,
    struct MsgPort **death_port)
{
    struct AfsplusArosHandler *state;
    struct Process *process;
    struct MsgPort *port;
    struct Message *message;
    struct DosPacket *packet;
    struct DosPacket *death_packet = NULL;
    struct AfsplusArosClaim *claim = NULL;
    struct FileSysStartupMsg *claimed_startup;
    char claim_name[AFSPLUS_CLAIM_NAME_BYTES];
    uint64_t held_generation = 0;
    uint32_t claim_result;
    int32_t error = ERROR_NO_FREE_STORE;
    uint32_t quit = 0;

    afsplus_aros_startup_trace(SysBase, UINT32_C(0x30100001));
#if defined(__AROSEXEC_SMP__)
    afsplus_aros_run_anywhere(SysBase);
#endif
    process = (struct Process *)FindTask(NULL);
    port = &process->pr_MsgPort;
    afsplus_aros_startup_trace(SysBase, UINT32_C(0x30100002));
    WaitPort(port);
    afsplus_aros_startup_trace(SysBase, UINT32_C(0x30100003));
    message = GetMsg(port);
    if (message == NULL || message->mn_Node.ln_Name == NULL)
        return RETURN_FAIL;
    packet = (struct DosPacket *)message->mn_Node.ln_Name;

    /* The medium is claimed before anything opens it. A startup message
     * that names no device or no partition is left to initialize_handler()
     * to refuse: nothing is opened for it. */
    claimed_startup = (struct FileSysStartupMsg *)BADDR(packet->dp_Arg2);
    if (claimed_startup != NULL && (IPTR)packet->dp_Arg2 >= 64
        && claimed_startup->fssm_Device != BNULL
        && claimed_startup->fssm_Environ != BNULL
        && ((struct DosEnvec *)BADDR(claimed_startup->fssm_Environ))
            ->de_TableSize >= DE_UPPERCYL)
    {
        const struct DosEnvec *environment =
            (const struct DosEnvec *)BADDR(claimed_startup->fssm_Environ);
        struct AfsplusArosClaimKey key;

        key.device = (const uint8_t *)AROS_BSTR_ADDR(
            claimed_startup->fssm_Device);
        /* The length the BSTR form of this build states, as
         * afsplus_packet.c reads it. */
#ifdef AROS_FAST_BSTR
        key.device_length = (uint32_t)strlen((const char *)key.device);
#else
        key.device_length = (uint32_t)AROS_BSTR_strlen(
            claimed_startup->fssm_Device);
#endif
        key.unit = (uint64_t)claimed_startup->fssm_Unit;
        key.flags = (uint64_t)claimed_startup->fssm_Flags;
        key.size_block = (uint64_t)environment->de_SizeBlock;
        key.surfaces = (uint64_t)environment->de_Surfaces;
        key.blocks_per_track = (uint64_t)environment->de_BlocksPerTrack;
        key.low_cylinder = (uint64_t)environment->de_LowCyl;
        key.high_cylinder = (uint64_t)environment->de_HighCyl;
        if (!afsplus_claim_name(claim_name, &key))
            claim_result = AFSPLUS_CLAIM_NAME_TOO_LONG;
        else
            claim_result = afsplus_claim_take(SysBase, claim_name,
                &process->pr_Task, port, &claim, &held_generation);
        if (claim_result == AFSPLUS_CLAIM_ALREADY_HELD)
        {
            bug("[AFSPLUS] %s is served by another instance; forwarding\n",
                claim_name);
            packet->dp_Res1 = DOSTRUE;
            packet->dp_Res2 = 0;
            reply_packet(port, SysBase, packet);
            return forward_to_claimed_instance(SysBase, port, claim_name,
                held_generation);
        }
        if (claim_result != AFSPLUS_CLAIM_TAKEN)
        {
            packet->dp_Res1 = DOSFALSE;
            packet->dp_Res2 = claim_result == AFSPLUS_CLAIM_NO_MEMORY
                ? ERROR_NO_FREE_STORE : (claim_result == AFSPLUS_CLAIM_UNSUPPORTED
                    ? ERROR_ACTION_NOT_KNOWN : ERROR_OBJECT_TOO_LARGE);
            reply_packet(port, SysBase, packet);
            return RETURN_FAIL;
        }
    }

    state = initialize_handler(SysBase, process, packet, &error);
    if (state == NULL || error != 0)
    {
#if AFSPLUS_AROS_TRACE_STARTUP
        afsplus_aros_startup_trace(SysBase,
            UINT32_C(0x3f000000) | ((uint32_t)error & UINT32_C(0x00ffffff)));
#else
        bug("[AFSPLUS] mount failed at %s: error %d\n",
            state != NULL ? state->startup_stage : "handler-allocation",
            (int)error);
#endif
        packet->dp_Res1 = DOSFALSE;
        packet->dp_Res2 = error;
        if (state != NULL)
            cleanup_handler(state);
        /* No forwarder may find this instance any more, and what one has
         * already queued here gets an answer. */
        afsplus_claim_release(SysBase, claim);
        refuse_queued_packets(SysBase, port);
        reply_packet(port, SysBase, packet);
        return RETURN_FAIL;
    }

    afsplus_aros_startup_trace(SysBase, UINT32_C(0x30200001));
    state->device_node->dol_Task = port;
    packet->dp_Res1 = DOSTRUE;
    packet->dp_Res2 = 0;
    afsplus_aros_startup_trace(SysBase, UINT32_C(0x30200002));
    reply_packet(port, SysBase, packet);
    afsplus_aros_startup_trace(SysBase, UINT32_C(0x30200003));

    if (state->volume_registered)
        disk_event(state, IECLASS_DISKINSERTED);
    open_shutdown(state);

    while (!quit)
    {
        ULONG shutdown_signal = state->shutdown_registered
            ? 1UL << state->shutdown_bit : 0;
        ULONG signals;

        afsplus_aros_startup_trace(SysBase, UINT32_C(0x30200004));
        signals = Wait((1UL << port->mp_SigBit)
            | (1UL << state->notify_port->mp_SigBit)
            | shutdown_signal
            | (state->timer_open
                ? 1UL << state->timer_port->mp_SigBit : 0));
        afsplus_aros_startup_trace(SysBase, UINT32_C(0x30200005));
        collect_notify_replies(state);
        while (!quit && (message = GetMsg(port)) != NULL)
        {
            packet = (struct DosPacket *)message->mn_Node.ln_Name;
            if (packet == NULL)
                continue;
            if (packet->dp_Type == ACTION_DIE)
            {
                struct DosLibrary *DOSBase = state->DOSBase;
                collect_notify_replies(state);
                /* A failed probe is not proof of removal. Only a successful
                 * TD_CHANGESTATE reporting an empty unit retires this mount. */
                if (!state->media_removed && require_media(state) == ERROR_NO_DISK)
                {
                    state->media_removed = 1;
                    afsplus_aros_packet_media_removed(state->packets);
                }
                /* Existing FileLocks still point at this node. Withdraw its
                 * name now but keep its memory and port until clients close. */
                if (state->media_removed && state->volume_registered)
                {
                    if (AttemptLockDosList(LDF_ALL | LDF_WRITE) == NULL)
                    {
                        packet->dp_Res1 = DOSFALSE;
                        packet->dp_Res2 = ERROR_OBJECT_IN_USE;
                        reply_packet(port, SysBase, packet);
                        continue;
                    }
                    state->volume_node->dol_Task = NULL;
                    RemDosEntry(state->volume_node);
                    state->volume_registered = 0;
                    UnLockDosList(LDF_ALL | LDF_WRITE);
                    disk_event(state, IECLASS_DISKREMOVED);
                }
            }
            afsplus_aros_startup_trace(SysBase, UINT32_C(0x40000000) |
                ((uint32_t)packet->dp_Type & UINT32_C(0x0fffffff)));
            retry_commit_policy(state);
            if (!afsplus_commit_tick_reads_only(packet->dp_Type))
                state->commit_changed = 1;
            error = afsplus_aros_packet_process(state->packets, packet);
            /* Kept by the packet layer: packet_complete replies later. */
            if (error == AFSPLUS_AROS_PACKET_DEFERRED)
                continue;
            if (error != 0)
                afsplus_aros_startup_trace(SysBase, UINT32_C(0x50000000) |
                    ((uint32_t)error & UINT32_C(0x0fffffff)));
            if (error != 0)
            {
                packet->dp_Res1 = DOSFALSE;
                packet->dp_Res2 = error;
            }
            quit = afsplus_aros_packet_should_quit(state->packets);
            if (quit)
            {
                state->device_node->dol_Task = NULL;
                death_packet = packet;
            }
            else
                reply_packet(port, SysBase, packet);
        }
        if (!quit)
        {
            write_for_shutdown(state, (signals & shutdown_signal) != 0);
            run_wait_timer(state);
        }
    }

    /* Retain the medium claim until unmount/flush and CloseDevice finish.
     * Releasing it first would let a new writer mount while cleanup still
     * writes the old filesystem. Forwarded packets may queue during cleanup;
     * the process port outlives state and is drained after claim withdrawal. */
    afsplus_aros_startup_trace(SysBase, UINT32_C(0x60000000));
    cleanup_handler(state);
    afsplus_claim_release(SysBase, claim);
    refuse_queued_packets(SysBase, port);

    /* ACTION_DIE returns only after handler-owned device references are gone.
     * The caller retains the DeviceNode for Assign DISMOUNT or later restart. */
    afsplus_aros_startup_trace(SysBase, UINT32_C(0x60000008));
    *death = death_packet;
    *death_port = port;
    return RETURN_OK;
}

extern void afsplus_aros_thread_cleanup(void);

LONG handler(struct ExecBase *SysBase)
{
    struct DosPacket *death = NULL;
    struct MsgPort *port = NULL;
    LONG result = handler_main(SysBase, &death, &port);

    afsplus_aros_thread_cleanup();
    /* The ACTION_DIE reply lets its sender unload this code, so it goes
     * last, under a Forbid that lasts until the process ends. */
    if (death != NULL)
    {
        Forbid();
        reply_packet(port, SysBase, death);
    }
    return result;
}
