/* time:u — clocks and time zones, answered from the host clock and the host's time zone.
 * Interfaces and command numbers are the Switch 1 ones (IStaticService, ISystemClock,
 * ISteadyClock, ITimeZoneService) until a request shows otherwise. Time-zone rules are opaque to
 * the game (it only hands them back), so a "rule" here is just a marker meaning "the host zone".
 * Layouts: SteadyClockTimePoint {s64 seconds, 16-byte source id}; SystemClockContext {s64 offset,
 * SteadyClockTimePoint}; CalendarTime {s16 year, s8 month, day, hour, minute, second, pad};
 * CalendarAdditionalInfo {u32 day of week, u32 day of year, char name[8], u32 dst, s32 utc offset}. */
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "rt.h"

static const uint8_t steady_source_id[16] = {'m', 'k', 'w', '-', 's', 't', 'e', 'a', 'd', 'y', '-', 'c', 'l', 'o', 'c', 'k'};

static int64_t steady_seconds(void) { return (int64_t)(host_ticks_ns() / 1000000000ull); }

/* System clock offset: posix time = steady seconds + offset. */
static int64_t system_offset(void) { return (int64_t)time(0) - steady_seconds(); }

static void out_bytes(IpcCtx *x, const void *p, size_t n) {
    uint32_t w[16] = {0};
    memcpy(w, p, n);
    for (size_t i = 0; i < (n + 3) / 4; i++) ipc_out_u32(x, w[i]);
}

static void out_time_point(IpcCtx *x, int64_t seconds) {
    ipc_out_u64(x, (uint64_t)seconds);
    out_bytes(x, steady_source_id, 16);
}

static void system_clock(CpuState *c, IpcCtx *x) {
    switch (x->req.cmd) {
    case 0: ipc_out_u64(x, (uint64_t)time(0)); return;  /* GetCurrentTime -> s64 posix seconds */
    case 2:                                              /* GetSystemClockContext -> 0x20 bytes */
        ipc_out_u64(x, (uint64_t)system_offset());
        out_time_point(x, steady_seconds());
        return;
    default: ipc_unimplemented(c, x);
    }
}

static void steady_clock(CpuState *c, IpcCtx *x) {
    switch (x->req.cmd) {
    case 0: out_time_point(x, steady_seconds()); return;  /* GetCurrentTimePoint */
    default: ipc_unimplemented(c, x);
    }
}

/* Calendar conversion in the host's zone. */
static void calendar(IpcCtx *x, int64_t posix) {
    time_t t = (time_t)posix;
    struct tm tm;
    localtime_r(&t, &tm);
    uint8_t ct[8] = {0};
    int16_t year = (int16_t)(tm.tm_year + 1900);
    memcpy(ct, &year, 2);
    ct[2] = (uint8_t)(tm.tm_mon + 1);
    ct[3] = (uint8_t)tm.tm_mday;
    ct[4] = (uint8_t)tm.tm_hour;
    ct[5] = (uint8_t)tm.tm_min;
    ct[6] = (uint8_t)tm.tm_sec;
    out_bytes(x, ct, 8);
    uint8_t info[0x18] = {0};
    uint32_t wday = (uint32_t)tm.tm_wday, yday = (uint32_t)tm.tm_yday, dst = tm.tm_isdst > 0;
    int32_t off = (int32_t)tm.tm_gmtoff;
    memcpy(info, &wday, 4);
    memcpy(info + 4, &yday, 4);
    snprintf((char *)info + 8, 8, "%s", tm.tm_zone ? tm.tm_zone : "UTC");
    memcpy(info + 0x10, &dst, 4);
    memcpy(info + 0x14, &off, 4);
    out_bytes(x, info, sizeof info);
}

static void time_zone(CpuState *c, IpcCtx *x) {
    switch (x->req.cmd) {
    case 0: {  /* GetDeviceLocationName -> 0x24-byte name */
        char name[0x24] = "Host";
        out_bytes(x, name, sizeof name);
        return;
    }
    case 4: {  /* LoadTimeZoneRule(location name) -> rule (B buffer): a marker for "host zone" */
        IpcBuffer b = ipc_out_buffer(x, 0);
        if (b.size) memset((void *)(uintptr_t)b.addr, 0, b.size);
        if (b.size >= 8) memcpy((void *)(uintptr_t)b.addr, "HOSTZONE", 8);
        return;
    }
    case 100:  /* ToCalendarTime(posix, rule) */
    case 101:  /* ToCalendarTimeWithMyRule(posix) */
        calendar(x, (int64_t)ipc_arg_u64(x, 0));
        return;
    default: ipc_unimplemented(c, x);
    }
}

/* The time shared page (0x1000 bytes) as the SDK's nn::time::detail::SharedMemoryClient reads it:
 * each block is a u32 generation counter followed by two entries, the reader taking entry
 * (counter & 1) and retrying if the counter moved.
 *   0x00 steady clock: entries {s64 internal offset, source id} at 0x08 + i*0x18
 *   0x38 user system clock context: entries SystemClockContext at 0x40 + i*0x20
 *   0x80 network system clock context: entries at 0x88 + i*0x20
 *   0xc8 automatic-correction flag
 *   0xd0 continuous adjustment: entries {s64 base ns, s64 multiplier, s64 shift, s64 offset,
 *        s64 clamp, source id} at 0xd8 + i*0x38; steady ns = tick ns + clamp(adjustment).
 * Steady time here is the guest's own system tick in nanoseconds with no adjustment, so posix
 * time = tick seconds + context offset. */
static KSharedMemory *time_shm;

static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

static void time_shm_fill(void) {
    uint8_t *p = time_shm->data;
    int64_t now_steady = steady_seconds();
    memcpy(p + 0x08 + 8, steady_source_id, 16);
    for (int ctx = 0x38; ctx <= 0x80; ctx += 0x48) {
        put64(p + ctx + 8, (uint64_t)system_offset());
        put64(p + ctx + 8 + 8, (uint64_t)now_steady);
        memcpy(p + ctx + 8 + 16, steady_source_id, 16);
    }
    memcpy(p + 0xd8 + 0x28, steady_source_id, 16);
}

void time_service(CpuState *c, IpcCtx *x) {
    switch (x->req.cmd) {
    case 20:  /* GetSharedMemoryNativeHandle -> copy handle */
        if (!time_shm) {
            time_shm = kshmem_new("time:SharedMemory", 0x1000);
            time_shm_fill();
        }
        x->copy[x->ncopy++] = kshmem_handle(time_shm);
        return;
    case 0: ipc_return_object(x, "time:ISystemClock(user)", system_clock, 0); return;
    case 1: ipc_return_object(x, "time:ISystemClock(network)", system_clock, 0); return;
    case 2: ipc_return_object(x, "time:ISteadyClock", steady_clock, 0); return;
    case 3: ipc_return_object(x, "time:ITimeZoneService", time_zone, 0); return;
    case 4: ipc_return_object(x, "time:ISystemClock(local)", system_clock, 0); return;
    case 100: ipc_out_u32(x, 1); return;  /* IsStandardUserSystemClockAutomaticCorrectionEnabled -> bool */
    case 200: ipc_out_u32(x, 0); return;  /* IsStandardNetworkSystemClockAccuracySufficient -> bool: no network sync (offline) */
    default: ipc_unimplemented(c, x);
    }
}
