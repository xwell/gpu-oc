/* gpu-oc: native x64 CLI. NVIDIA GPU clock, power, fan control and telemetry. */
#define _POSIX_C_SOURCE 200809L
#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <limits.h>
#include <ctype.h>
#include <stdbool.h>
#include <signal.h>
#include <time.h>
#include <sys/stat.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shlobj.h>
#include <io.h>
#define flush_disk(f) _commit(_fileno(f))
#else
#include <unistd.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/types.h>
#include <dlfcn.h>
#define flush_disk(f) fsync(fileno(f))
#endif

#define MAX_GPUS 64

typedef uint32_t U;
typedef void *Device;
typedef struct {
    U version;
    int domain, state, value, min, max;
} Offset;
typedef struct {
    uint64_t total, free, used;
} MemInfo;
typedef union {
    double dVal;
    int32_t siVal;
    uint32_t uiVal;
    uint64_t ullVal;
    int64_t sllVal;
} NvmlValue;
typedef struct {
    U fieldId;
    U scopeId;
    int64_t timestamp;
    int64_t latencyUsec;
    int valueType;
    int nvmlReturn;
    NvmlValue value;
} FieldValue;
typedef struct {
    U version, mask, index, slot, layout, min, max, nom, applied, id;
} Record;

typedef enum { FAN_NONE = 0, FAN_FIXED, FAN_TARGET_TEMP, FAN_AUTO } FanMode;
typedef struct {
    FanMode mode;
    int speed;
    int target;
    int min_speed;
    int max_speed;
} FanSpec;

static Device gpu;
static bool preview;
static char directory[1024], journal[1200], uuid[96];
static volatile sig_atomic_t stop_requested;
#ifdef _WIN32
static HANDLE lock_handle;
#else
static int lock_fd = -1;
#endif

#define API(ret, name, params) static ret(*name) params
API(int, Init_v2, (void));
API(int, Shutdown, (void));
API(const char *, ErrorString, (int));
API(int, DeviceGetCount_v2, (U *));
API(int, DeviceGetHandleByIndex_v2, (U, Device *));
API(int, DeviceGetHandleByUUID, (const char *, Device *));
API(int, DeviceGetUUID, (Device, char *, U));
API(int, DeviceGetName, (Device, char *, U));
API(int, DeviceGetMemoryInfo, (Device, MemInfo *));
API(int, DeviceGetArchitecture, (Device, U *));
API(int, DeviceGetPowerUsage, (Device, U *));
API(int, DeviceGetPowerManagementLimit, (Device, U *));
API(int, DeviceGetPowerManagementLimitConstraints, (Device, U *, U *));
API(int, DeviceGetPowerManagementDefaultLimit, (Device, U *));
API(int, DeviceSetPowerManagementLimit, (Device, U));
API(int, DeviceGetClockOffsets, (Device, Offset *));
API(int, DeviceSetClockOffsets, (Device, Offset *));
API(int, DeviceGetGpcClkVfOffset, (Device, int *));
API(int, DeviceGetClockInfo, (Device, int, U *));
API(int, DeviceGetMinMaxClockOfPState, (Device, int, int, U *, U *));
API(int, DeviceSetMemoryLockedClocks, (Device, U, U));
API(int, DeviceSetGpuLockedClocks, (Device, U, U));
API(int, DeviceResetMemoryLockedClocks, (Device));
API(int, DeviceResetGpuLockedClocks, (Device));
API(int, DeviceGetTemperature, (Device, int, U *));
API(int, DeviceGetFieldValues, (Device, int, FieldValue *));
API(int, DeviceGetNumFans, (Device, U *));
API(int, DeviceGetFanSpeed, (Device, U *));
API(int, DeviceGetFanSpeed_v2, (Device, U, U *));
API(int, DeviceGetMinMaxFanSpeed, (Device, U *, U *));
API(int, DeviceSetFanSpeed_v2, (Device, U, U));
API(int, DeviceSetDefaultFanSpeed_v2, (Device, U));
API(int, DeviceSetFanControlPolicy, (Device, U, U));
API(int, InternalGetExportTable, (const unsigned char **, const unsigned char *));
API(int, control, (Device, U, void *, U));

static int fail(const char *s) {
    fprintf(stderr, "%s\n", s);
    return 1;
}
static int checked(int rc, const char *s) {
    if (rc)
        fprintf(stderr, "%s: %s (%d)\n", s, ErrorString(rc), rc);
    return rc != 0;
}
static void sleep_ms(unsigned ms) {
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    struct timespec delay = {(time_t)(ms / 1000), (long)((ms % 1000) * 1000000UL)};
    nanosleep(&delay, NULL);
#endif
}
#ifdef _WIN32
static BOOL WINAPI console_handler(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
        stop_requested = 1;
        return TRUE;
    }
    return FALSE;
}
static void install_signal_handlers(void) { SetConsoleCtrlHandler(console_handler, TRUE); }
#else
static void handle_signal(int sig) {
    (void)sig;
    stop_requested = 1;
}
static void install_signal_handlers(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
}
#endif

#ifdef _WIN32
static HMODULE lib;
#define symbol(n) GetProcAddress(lib, "nvml" #n)
#else
static void *lib;
#define symbol(n) dlsym(lib, "nvml" #n)
#endif
#define LOAD(n)                                                                                    \
    do {                                                                                           \
        void *p = (void *)symbol(n);                                                               \
        memcpy(&n, &p, sizeof(n));                                                                 \
    } while (0)
#define REQUIRED(n)                                                                                \
    do {                                                                                           \
        LOAD(n);                                                                                   \
        if (!n)                                                                                    \
            return fail("Missing NVML export: " #n);                                               \
    } while (0)
static int load_driver(void) {
#ifdef _WIN32
    lib = LoadLibraryExW(L"nvml.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
#else
    lib = dlopen("libnvidia-ml.so.1", RTLD_NOW | RTLD_LOCAL);
#endif
    if (!lib)
        return fail("Cannot load the NVIDIA driver library.");
    REQUIRED(Init_v2);
    REQUIRED(Shutdown);
    REQUIRED(ErrorString);
    REQUIRED(DeviceGetCount_v2);
    REQUIRED(DeviceGetHandleByIndex_v2);
    REQUIRED(DeviceGetUUID);
    REQUIRED(DeviceGetClockInfo);
    REQUIRED(DeviceGetPowerManagementLimitConstraints);
    REQUIRED(DeviceGetPowerManagementDefaultLimit);
    REQUIRED(DeviceSetPowerManagementLimit);
    LOAD(DeviceGetHandleByUUID);
    LOAD(DeviceGetName);
    LOAD(DeviceGetMemoryInfo);
    LOAD(DeviceGetPowerUsage);
    LOAD(DeviceGetPowerManagementLimit);
    LOAD(DeviceGetClockOffsets);
    LOAD(DeviceSetClockOffsets);
    LOAD(DeviceGetGpcClkVfOffset);
    LOAD(DeviceGetArchitecture);
    LOAD(DeviceGetMinMaxClockOfPState);
    LOAD(InternalGetExportTable);
    LOAD(DeviceSetMemoryLockedClocks);
    LOAD(DeviceSetGpuLockedClocks);
    LOAD(DeviceResetMemoryLockedClocks);
    LOAD(DeviceResetGpuLockedClocks);
    LOAD(DeviceGetTemperature);
    LOAD(DeviceGetFieldValues);
    LOAD(DeviceGetNumFans);
    LOAD(DeviceGetFanSpeed);
    LOAD(DeviceGetFanSpeed_v2);
    LOAD(DeviceGetMinMaxFanSpeed);
    LOAD(DeviceSetFanSpeed_v2);
    LOAD(DeviceSetDefaultFanSpeed_v2);
    LOAD(DeviceSetFanControlPolicy);
    return 0;
}

static void release_lock(void) {
#ifdef _WIN32
    if (lock_handle) {
        ReleaseMutex(lock_handle);
        CloseHandle(lock_handle);
        lock_handle = NULL;
    }
#else
    if (lock_fd >= 0) {
        close(lock_fd);
        lock_fd = -1;
    }
#endif
}

static int prepare_files(void) {
    release_lock();
    if (checked(DeviceGetUUID(gpu, uuid, sizeof(uuid)), "GPU UUID"))
        return 1;
    for (char *p = uuid; *p; ++p)
        if (!isalnum((unsigned char)*p) && *p != '_' && *p != '-')
            return fail("Invalid GPU UUID.");
#ifdef _WIN32
    char base[MAX_PATH], name[128];
    if (FAILED(SHGetFolderPathA(NULL, CSIDL_COMMON_APPDATA, NULL, 0, base)))
        return fail("ProgramData unavailable.");
    snprintf(directory, sizeof(directory), "%s\\GpuOc", base);
    snprintf(name, sizeof(name), "Global\\GpuOc-%s", uuid);
    lock_handle = CreateMutexA(NULL, FALSE, name);
    DWORD wait = lock_handle ? WaitForSingleObject(lock_handle, 0) : WAIT_FAILED;
    if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED) {
        if (lock_handle) {
            CloseHandle(lock_handle);
            lock_handle = NULL;
        }
        return fail("GPU lock unavailable.");
    }
#else
    strcpy(directory, "/var/lib/GpuOc");
#endif
    snprintf(journal, sizeof(journal), "%s/p5_%s.state", directory, uuid);
    if (!preview) {
#ifdef _WIN32
        if (!CreateDirectoryA(directory, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) {
            release_lock();
            return fail("Cannot create recovery directory.");
        }
#else
        if (mkdir(directory, 0700) && errno != EEXIST)
            return fail("Cannot create recovery directory (run as root).");
        struct stat st;
        if (lstat(directory, &st) || !S_ISDIR(st.st_mode) || st.st_uid || (st.st_mode & 0022))
            return fail("Unsafe recovery directory permissions.");
        char path[1200];
        snprintf(path, sizeof(path), "%s/%s.lock", directory, uuid);
        lock_fd = open(path, O_NOFOLLOW | O_CREAT | O_RDWR | O_CLOEXEC, 0600);
        if (lock_fd < 0 || flock(lock_fd, LOCK_EX | LOCK_NB)) {
            release_lock();
            return fail("GPU lock unavailable.");
        }
#endif
    }
    return 0;
}

#define FIELD(k, f)                                                                                \
    { k, offsetof(Record, f) }
static const struct {
    const char *key;
    size_t offset;
} fields[] = {FIELD("version", version),     FIELD("clk_domains_mask", mask),
              FIELD("target_idx", index),    FIELD("mclk_slot", slot),
              FIELD("layout_index", layout), FIELD("orig_min", min),
              FIELD("orig_max", max),        FIELD("orig_nom", nom),
              FIELD("applied_khz", applied), FIELD("pstate_id", id)};
static int read_record(Record *r, bool *exists) {
    FILE *f = fopen(journal, "rb");
    *exists = f != NULL;
    if (!f)
        return errno == ENOENT ? 0 : fail("Cannot read recovery record.");
    unsigned seen = 0;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char *s = line;
        if (!seen && !strncmp(s, "\xef\xbb\xbf", 3))
            s += 3;
        s[strcspn(s, "\r\n")] = 0;
        if (!*s)
            continue;
        char *eq = strchr(s, '=');
        if (!eq) {
            seen = 0;
            break;
        }
        *eq++ = 0;
        char *end;
        errno = 0;
        unsigned long long v = strtoull(eq, &end, 10);
        if (!isdigit((unsigned char)*eq) || *end || errno || v > UINT32_MAX) {
            seen = 0;
            break;
        }
        size_t i = 0;
        while (i < 10 && strcmp(s, fields[i].key))
            ++i;
        if (i == 10 || (seen & (1u << i))) {
            seen = 0;
            break;
        }
        memcpy((char *)r + fields[i].offset, &(U){(U)v}, sizeof(U));
        seen |= 1u << i;
    }
    bool ok = feof(f) && !ferror(f) && seen == 1023;
    fclose(f);
    return ok ? 0 : fail("Invalid recovery record.");
}
static int save_record(const Record *r) {
    char tmp[1250];
    snprintf(tmp, sizeof(tmp), "%s.tmp.native", journal);
    FILE *f = fopen(tmp, "wb");
    if (!f)
        return fail("Cannot create recovery record.");
    for (size_t i = 0; i < 10; ++i) {
        U v;
        memcpy(&v, (const char *)r + fields[i].offset, sizeof(v));
        fprintf(f, "%s=%u\n", fields[i].key, v);
    }
    bool ok = !ferror(f) && fflush(f) == 0 && flush_disk(f) == 0;
    if (fclose(f))
        ok = false;
#ifdef _WIN32
    if (ok)
        ok = MoveFileExA(tmp, journal, MOVEFILE_WRITE_THROUGH) != 0;
#else
    if (ok)
        ok = link(tmp, journal) == 0;
#endif
    remove(tmp);
    return ok ? 0 : fail("Cannot publish recovery record; GPU table untouched.");
}

/* Sizes are in bytes; strides and indices below are in 32-bit words. */
typedef struct {
    U info_bytes, info_stride, ctrl_bytes, ctrl_stride;
} Layout;
static const Layout layouts[] = {{0x450c, 0x8a, 0x4b0c, 0x96}, {0x3a8c, 0x75, 0x450c, 0x8a}};
typedef struct {
    U id, scale;
} Domain;
static U read_flag, write_flag, layout_id, info[0x450c / 4];
typedef struct {
    U w[0x4b0c / 4];
} Table;
static const U cmd_domain = 0x20801064, cmd_info = 0x208020a7, cmd_get = 0x208020a9,
               cmd_set = 0x208020aa, cmd_therm_info = 0x2080053a, cmd_therm_status = 0x2080053b;
static bool retryable(int rc) { return rc == 2 || rc == 3 || rc == 25; }
static int domain_dev(Device dev, U public_id, Domain *out) {
    U b[130] = {0, 1, public_id};
    int rc = control(dev, cmd_domain | read_flag, b, sizeof(b));
    if (rc)
        return rc;
    if (b[1] != 1 || b[2] != public_id || !b[3] || !b[5])
        return 2;
    out->id = b[3];
    out->scale = b[5];
    return 0;
}
static int domain(U public_id, Domain *out) { return domain_dev(gpu, public_id, out); }
static int init_rm_dev(Device dev, bool quiet) {
    static const unsigned char guid[] = {0xc4, 0xfe, 0x3e, 0x6c, 0xc9, 0x8f, 0x6c, 0x4e,
                                         0xa3, 0x27, 0xee, 0x69, 0x6e, 0x12, 0xf7, 0xc4};
    if (control)
        return 0;
    const unsigned char *exports = NULL;
    if (!InternalGetExportTable)
        return quiet ? 1 : fail("RM interface unavailable.");
    int rc = InternalGetExportTable(&exports, guid);
    if (rc)
        return quiet ? 1 : checked(rc, "NVML export table");
    uint64_t size = 0;
    if (exports)
        memcpy(&size, exports, sizeof(size));
    if (sizeof(void *) != 8 || size < 0x108)
        return quiet ? 1 : fail("Unsupported RM export table.");
    memcpy(&control, exports + 0x100, sizeof(control));
    if (!control)
        return quiet ? 1 : fail("Missing RM control.");
    Domain mem;
    read_flag = 0x8000;
    rc = domain_dev(dev, 4, &mem);
    if (retryable(rc)) {
        read_flag = 0;
        rc = domain_dev(dev, 4, &mem);
    }
    if (rc)
        control = NULL;
    write_flag = read_flag ? 0xc000 : 0;
    return quiet ? (rc != 0) : checked(rc, "RM clock domain");
}
static int init_rm(void) { return init_rm_dev(gpu, false); }
static int read_info(void) {
    if (init_rm())
        return 1;
    for (layout_id = 0; layout_id < 2; ++layout_id) {
        memset(info, 0, sizeof(info));
        int rc = control(gpu, cmd_info | read_flag, info, layouts[layout_id].info_bytes);
        if (!rc)
            return (info[0] == 5 || info[0] == 9) && info[1] ? 0 : fail("Unknown P-state layout.");
        if (!retryable(rc) || layout_id == 1)
            return checked(rc, "RM P-state info");
    }
    return 1;
}
static U state_id(U index) { return info[4 + index * layouts[layout_id].info_stride]; }
static U slot(void) { return info[0] == 5 ? 11 : 2; }
static U *memory(Table *t, U idx) {
    return t->w + idx * layouts[layout_id].ctrl_stride + slot() * 4 + 6;
}
static U core_max(Table *t, U idx) {
    return t->w[idx * layouts[layout_id].ctrl_stride + (info[0] == 5 ? 0x2b : 7)];
}
static int get_table(U mask, Table *t) {
    memset(t, 0, sizeof(*t));
    t->w[0] = info[0];
    t->w[1] = mask;
    t->w[2] = info[2];
    if (checked(control(gpu, cmd_get | read_flag, t->w, layouts[layout_id].ctrl_bytes),
                "Read P-state"))
        return 1;
    return t->w[0] == info[0] && t->w[1] == mask && t->w[2] == info[2]
               ? 0
               : fail("P-state header mismatch.");
}
static int write_table(Table *t, U idx, U khz) {
    U *m = memory(t, idx);
    m[0] = m[1] = m[2] = khz;
    if (checked(control(gpu, cmd_set | write_flag, t->w, layouts[layout_id].ctrl_bytes),
                "Write P-state"))
        return 1;
    Table after;
    if (get_table(1u << idx, &after))
        return 1;
    return memcmp(t->w, after.w, layouts[layout_id].ctrl_bytes) == 0
               ? 0
               : fail("P-state readback mismatch.");
}
static bool convert(U mhz, Domain d, U *khz);

static int resolve_record(U requested_mhz, bool *already_applied) {
    Record r;
    bool exists;
    if (read_record(&r, &exists))
        return 1;
    if (!exists)
        return 0;
    if (read_info())
        return 1;
    if (r.index >= 32 || !(info[1] & (1u << r.index)) || state_id(r.index) != r.id || !r.id ||
        (r.id & (r.id - 1)) || r.layout != layout_id || r.version != info[0] || r.mask != info[2] ||
        r.slot != slot() || !r.applied || r.min <= r.applied || r.min != r.max || r.max != r.nom)
        return fail("Recovery record does not match live layout.");
    Table t;
    if (get_table(1u << r.index, &t))
        return 1;
    U *m = memory(&t, r.index);
    if (m[0] != m[1] || m[1] != m[2] || (m[0] != r.min && m[0] != r.applied))
        return fail("Unexpected live memory entry; retaining recovery record.");
    if (requested_mhz && m[0] == r.applied) {
        Domain d;
        U desired;
        if (checked(domain(4, &d), "Memory domain") || !convert(requested_mhz, d, &desired))
            return 1;
        if (desired == r.applied) {
            *already_applied = true;
            return 0;
        }
    }
    printf("Restore P-state memory to %u kHz\n", r.min);
    if (preview)
        return 0;
    if (m[0] != r.min && write_table(&t, r.index, r.min))
        return 1;
    return remove(journal) == 0 ? 0 : fail("Cannot remove verified recovery record.");
}

static int restore(void) { return resolve_record(0, NULL); }

static bool has_journal(void) {
    FILE *f = fopen(journal, "rb");
    if (!f)
        return false;
    fclose(f);
    return true;
}

static bool convert(U mhz, Domain d, U *khz) {
    uint64_t k = (uint64_t)mhz * 100000 / d.scale;
    if (!k || k > UINT32_MAX)
        return false;
    *khz = (U)k;
    return true;
}
static int verify_range(int clock, int state, Domain d, const U *low, U high) {
    U min, max, k;
    if (!DeviceGetMinMaxClockOfPState)
        return fail("Cannot verify P-state clock range.");
    if (checked(DeviceGetMinMaxClockOfPState(gpu, clock, state, &min, &max), "Clock range"))
        return 1;
    if ((low && (!convert(min, d, &k) || k != *low)) || !convert(max, d, &k) || k != high)
        return fail("Driver table does not match public clock range.");
    printf("Verified P%d %s %u..%u MHz\n", state, clock == 2 ? "memory" : "core", min, max);
    return 0;
}
static int prepare_memory(U mhz, bool *pstate_modified) {
    /* Always resolve an earlier transaction before selecting the next slot. */
    if (pstate_modified)
        *pstate_modified = false;
    bool already_applied = false;
    if (resolve_record(mhz, &already_applied))
        return 1;
    if (already_applied)
        return 0;
    if (mhz != 405 && mhz != 810)
        return 0;
    U arch;
    if (!DeviceGetArchitecture || DeviceGetArchitecture(gpu, &arch) || arch < 4 ||
        arch >= 0xfffffffe)
        return mhz == 810 ? 0 : fail("Unsupported architecture for 405 MHz.");
    if (read_info())
        return mhz == 810 ? 0 : 1;
    int target = -1, p8 = -1;
    U seen = 0;
    for (U i = 0; i < 32; ++i) {
        if (!(info[1] & (1u << i)))
            continue;
        U id = state_id(i);
        if (!id || (id & (id - 1)) || (seen & id))
            return fail("Invalid P-state ID.");
        seen |= id;
        if (id == 0x20)
            target = (int)i;
        if (id == 0x100)
            p8 = (int)i;
    }
    if (mhz == 810 && seen != 0x101)
        return 0;
    if (p8 < 0)
        return fail("Missing P8.");
    Domain mem, core;
    U khz;
    if (checked(domain(4, &mem), "Memory domain") || checked(domain(1, &core), "Graphics domain"))
        return 1;
    if (!convert(mhz, mem, &khz))
        return fail("Invalid memory frequency.");
    Table t;
    if (target < 0) {
        if (get_table(info[1], &t))
            return 1;
        U highest = 0, best = UINT32_MAX;
        for (U i = 0; i < 32; ++i)
            if ((info[1] & (1u << i)) && core_max(&t, i) > highest)
                highest = core_max(&t, i);
        for (U i = 0; i < 32; ++i) {
            if (!(info[1] & (1u << i)))
                continue;
            U *m = memory(&t, i);
            if (core_max(&t, i) == highest && m[0] == m[1] && m[1] == m[2] && m[0] >= khz &&
                m[0] < best) {
                best = m[0];
                target = (int)i;
            }
        }
        if (target < 0)
            return fail("No compatible high-core P-state.");
    }
    if (get_table(1u << p8, &t))
        return 1;
    U *floor = memory(&t, p8);
    U p8core = core_max(&t, p8);
    if (!floor[0] || floor[0] != floor[1] || floor[1] != floor[2] || floor[0] > khz)
        return fail("Invalid P8 floor.");
    if (verify_range(2, 8, mem, floor, floor[1]) || verify_range(0, 8, core, NULL, p8core))
        return 1;
    if (get_table(1u << target, &t))
        return 1;
    U *m = memory(&t, target);
    if (m[0] < khz || m[0] != m[1] || m[1] != m[2] || core_max(&t, target) <= p8core)
        return fail("Invalid target memory entry or core ceiling.");
    int state = 0;
    while ((1u << state) != state_id(target))
        ++state;
    if (verify_range(2, state, mem, m, m[1]) ||
        verify_range(0, state, core, NULL, core_max(&t, target)))
        return 1;
    printf("P%d memory: %u -> %u kHz\n", state, m[0], khz);
    if (preview || m[0] == khz)
        return 0;
    Record r = {info[0], info[2], (U)target, slot(), layout_id,
                m[0],    m[1],    m[2],      khz,    state_id(target)};
    if (save_record(&r))
        return 1;
    if (write_table(&t, target, khz)) {
        if (restore())
            fprintf(stderr, "Recovery pending: %s\n", journal);
        return 1;
    }
    if (pstate_modified)
        *pstate_modified = true;
    return 0;
}
static int clock_limit(bool mem, U min, U max) {
    int rc = 13;
    if (max) {
        if (mem && DeviceSetMemoryLockedClocks)
            rc = DeviceSetMemoryLockedClocks(gpu, min, max);
        if (!mem && DeviceSetGpuLockedClocks)
            rc = DeviceSetGpuLockedClocks(gpu, min, max);
    } else {
        if (mem && DeviceResetMemoryLockedClocks)
            rc = DeviceResetMemoryLockedClocks(gpu);
        if (!mem && DeviceResetGpuLockedClocks)
            rc = DeviceResetGpuLockedClocks(gpu);
    }
    if (rc != 3 && rc != 13)
        return checked(rc, "Clock limit");
    if (init_rm())
        return 1;
    Domain d;
    if (checked(domain(mem ? 4 : 1, &d), "Clock limit domain"))
        return 1;
    U limits[0x13c08 / 4] = {2};
    limits[2] = mem ? 0x78 : 0x79;
    limits[81] = mem ? 0x75 : 0x76;
    if (max) {
        limits[3] = limits[82] = 2;
        limits[6] = limits[85] = d.id;
        if (!convert(min, d, &limits[5]) || !convert(max, d, &limits[84]))
            return fail("Invalid clock limit.");
    }
    return checked(control(gpu, 0x208020af | write_flag, limits, sizeof(limits)), "RM clock limit");
}
static int offset(int clock, int value, bool apply) {
    if (!DeviceGetClockOffsets || (apply && !DeviceSetClockOffsets))
        return fail("Offset API unavailable.");
    for (int state = 0; state <= 2; state += 2) {
        Offset o = {(1u << 24) | sizeof(o), clock, state, 0, 0, 0};
        if (checked(DeviceGetClockOffsets(gpu, &o), "Read offset"))
            return 1;
        if (value < o.min || value > o.max)
            return fail("Offset outside driver limits.");
        if (!apply || o.value == value)
            continue;
        o.value = value;
        if (checked(DeviceSetClockOffsets(gpu, &o), "Set offset") ||
            checked(DeviceGetClockOffsets(gpu, &o), "Verify offset"))
            return 1;
        if (o.value != value)
            return fail("Offset readback mismatch.");
    }
    return 0;
}
static int clear_offset(int clock, bool allow_unsupported) {
    if (!DeviceGetClockOffsets || !DeviceSetClockOffsets)
        return allow_unsupported ? 0 : fail("Offset API unavailable.");
    int err = 0;
    for (int state = 0; state <= 2; state += 2) {
        Offset o = {(1u << 24) | sizeof(o), clock, state, 0, 0, 0};
        int rc = DeviceGetClockOffsets(gpu, &o);
        if (rc == 3 && allow_unsupported)
            continue;
        if (checked(rc, "Read offset")) {
            err = 1;
            continue;
        }
        if (o.value == 0)
            continue;
        if (0 < o.min || 0 > o.max) {
            err |= fail("0 MHz offset outside driver limits.");
            continue;
        }
        o.value = 0;
        if (checked(DeviceSetClockOffsets(gpu, &o), "Clear offset") ||
            checked(DeviceGetClockOffsets(gpu, &o), "Verify cleared offset")) {
            err = 1;
            continue;
        }
        if (o.value != 0)
            err |= fail("Cleared offset readback mismatch.");
    }
    return err;
}

/* Fan control and target-temperature background daemon helpers. */
static U get_num_fans(Device dev) {
    U n = 1;
    if (DeviceGetNumFans && DeviceGetNumFans(dev, &n) == 0 && n > 0)
        return n;
    return 1;
}

static int set_gpu_fan_speed(Device dev, int speed, bool quiet) {
    if (!DeviceSetFanSpeed_v2)
        return quiet ? 1 : fail("Fan speed API unavailable.");
    U nfans = get_num_fans(dev);
    U hw_min = 0, hw_max = 100;
    bool has_bounds = DeviceGetMinMaxFanSpeed && DeviceGetMinMaxFanSpeed(dev, &hw_min, &hw_max) == 0;
    for (U f = 0; f < nfans; ++f) {
        U target = (U)speed;
        int rc = DeviceSetFanSpeed_v2(dev, f, target);
        if (rc == 2 && has_bounds) {
            if (target < hw_min)
                target = hw_min;
            if (target > hw_max)
                target = hw_max;
            rc = DeviceSetFanSpeed_v2(dev, f, target);
        }
        if (rc)
            return quiet ? 1 : checked(rc, "Set fan speed");
    }
    return 0;
}

static int reset_gpu_fan_speed(Device dev) {
    if (!DeviceSetDefaultFanSpeed_v2 && !DeviceSetFanControlPolicy)
        return 0;
    U nfans = get_num_fans(dev);
    for (U f = 0; f < nfans; ++f) {
        int rc = 3;
        if (DeviceSetDefaultFanSpeed_v2)
            rc = DeviceSetDefaultFanSpeed_v2(dev, f);
        if (rc == 3 && DeviceSetFanControlPolicy)
            rc = DeviceSetFanControlPolicy(dev, f, 0);
        if (rc && rc != 3)
            return checked(rc, "Restore default fan speed");
    }
    return 0;
}

static void format_fan_spec(const FanSpec *f, char *buf, size_t n) {
    if (f->mode == FAN_FIXED)
        snprintf(buf, n, "%d", f->speed);
    else if (f->mode == FAN_TARGET_TEMP)
        snprintf(buf, n, "t:%d[%d-%d]", f->target, f->min_speed, f->max_speed);
    else if (f->mode == FAN_AUTO)
        snprintf(buf, n, "auto");
    else
        snprintf(buf, n, "none");
}

static void stop_fan_daemon(const char *gpu_uuid) {
    char pidpath[1200];
    snprintf(pidpath, sizeof(pidpath), "%s/fan_%s.pid", directory, gpu_uuid);
#ifdef _WIN32
    char evname[160];
    snprintf(evname, sizeof(evname), "Global\\GpuOc-FanStop-%s", gpu_uuid);
    HANDLE ev = OpenEventA(EVENT_MODIFY_STATE, FALSE, evname);
    if (ev) {
        SetEvent(ev);
        CloseHandle(ev);
        for (int i = 0; i < 40; ++i) {
            sleep_ms(50);
            HANDLE check = OpenEventA(SYNCHRONIZE, FALSE, evname);
            if (!check)
                break;
            CloseHandle(check);
        }
    }
    remove(pidpath);
#else
    FILE *f = fopen(pidpath, "r");
    if (!f)
        return;
    long pid = 0;
    int scanned = fscanf(f, "%ld", &pid);
    fclose(f);
    if (scanned == 1 && pid > 1) {
        char cmdpath[128], cmdbuf[512];
        snprintf(cmdpath, sizeof(cmdpath), "/proc/%ld/cmdline", pid);
        FILE *cf = fopen(cmdpath, "rb");
        bool match = false;
        if (cf) {
            size_t len = fread(cmdbuf, 1, sizeof(cmdbuf) - 1, cf);
            fclose(cf);
            cmdbuf[len] = 0;
            bool has_flag = false, has_uuid = false;
            for (size_t pos = 0; pos < len;) {
                const char *arg = cmdbuf + pos;
                if (!strcmp(arg, "--_fan-daemon"))
                    has_flag = true;
                else if (!strcmp(arg, gpu_uuid))
                    has_uuid = true;
                pos += strlen(arg) + 1;
            }
            match = has_flag && has_uuid;
        }
        if (match) {
            kill((pid_t)pid, SIGTERM);
            for (int i = 0; i < 50; ++i) {
                if (kill((pid_t)pid, 0) != 0)
                    break;
                sleep_ms(20);
            }
            if (kill((pid_t)pid, 0) == 0) {
                kill((pid_t)pid, SIGKILL);
                sleep_ms(50);
            }
        }
    }
    remove(pidpath);
#endif
}

static int start_fan_daemon(U gpu_index, const char *gpu_uuid, const FanSpec *spec) {
    stop_fan_daemon(gpu_uuid);
    char pidpath[1200];
    snprintf(pidpath, sizeof(pidpath), "%s/fan_%s.pid", directory, gpu_uuid);
    char idx_s[16], target_s[16], min_s[16], max_s[16];
    snprintf(idx_s, sizeof(idx_s), "%u", gpu_index);
    snprintf(target_s, sizeof(target_s), "%d", spec->target);
    snprintf(min_s, sizeof(min_s), "%d", spec->min_speed);
    snprintf(max_s, sizeof(max_s), "%d", spec->max_speed);
#ifdef _WIN32
    char exe[MAX_PATH];
    DWORD n = GetModuleFileNameA(NULL, exe, sizeof(exe));
    if (!n || n >= sizeof(exe))
        return fail("Cannot resolve executable path for fan controller.");
    char cmdline[1024];
    snprintf(cmdline, sizeof(cmdline), "\"%s\" --_fan-daemon %s %s %s %s %s", exe, idx_s, gpu_uuid,
             target_s, min_s, max_s);
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    if (!CreateProcessA(exe, cmdline, NULL, NULL, FALSE, DETACHED_PROCESS | CREATE_NO_WINDOW, NULL,
                        NULL, &si, &pi))
        return fail("Cannot start background fan controller.");
    FILE *pf = fopen(pidpath, "wb");
    if (pf) {
        fprintf(pf, "%lu\n", (unsigned long)pi.dwProcessId);
        fclose(pf);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 0;
#else
    char exe[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n <= 0 || (size_t)n >= sizeof(exe))
        return fail("Cannot resolve executable path for fan controller.");
    exe[n] = '\0';
    pid_t pid = fork();
    if (pid < 0)
        return fail("Cannot fork background fan controller.");
    if (pid == 0) {
        setsid();
        int nullfd = open("/dev/null", O_RDWR);
        if (nullfd >= 0) {
            dup2(nullfd, STDIN_FILENO);
            dup2(nullfd, STDOUT_FILENO);
            dup2(nullfd, STDERR_FILENO);
            if (nullfd > 2)
                close(nullfd);
        }
        char *args[] = {exe, "--_fan-daemon", idx_s, (char *)gpu_uuid, target_s, min_s, max_s,
                        NULL};
        execv(exe, args);
        _exit(127);
    }
    FILE *pf = fopen(pidpath, "wb");
    if (pf) {
        fprintf(pf, "%ld\n", (long)pid);
        fclose(pf);
    }
    return 0;
#endif
}

static int run_fan_daemon(int argc, char **argv) {
    if (argc != 7)
        return 1;
    U idx = (U)strtoul(argv[2], NULL, 10);
    const char *target_uuid = argv[3];
    int target_temp = atoi(argv[4]);
    int min_fan = atoi(argv[5]);
    int max_fan = atoi(argv[6]);
    if (target_temp <= 0 || min_fan < 0 || max_fan > 100 || min_fan > max_fan)
        return 1;
    if (load_driver() || Init_v2() != 0)
        return 1;
    if (!DeviceGetTemperature || !DeviceSetFanSpeed_v2) {
        Shutdown();
        return 1;
    }
    Device dev = NULL;
    if (DeviceGetHandleByUUID && DeviceGetHandleByUUID(target_uuid, &dev) == 0) {
        /* resolved by UUID */
    } else if (DeviceGetHandleByIndex_v2(idx, &dev) == 0) {
        char live_uuid[96] = {0};
        if (DeviceGetUUID(dev, live_uuid, sizeof(live_uuid)) != 0 ||
            strcmp(live_uuid, target_uuid) != 0)
            dev = NULL;
    }
    if (!dev) {
        Shutdown();
        return 1;
    }
#ifdef _WIN32
    char evname[160];
    snprintf(evname, sizeof(evname), "Global\\GpuOc-FanStop-%s", target_uuid);
    HANDLE stop_ev = CreateEventA(NULL, TRUE, FALSE, evname);
    if (!stop_ev) {
        Shutdown();
        return 1;
    }
#else
    signal(SIGHUP, SIG_IGN);
    install_signal_handlers();
#endif
    U cur_u = 0;
    int cur_fan = (min_fan + max_fan) / 2;
    if (DeviceGetFanSpeed_v2 && DeviceGetFanSpeed_v2(dev, 0, &cur_u) == 0)
        cur_fan = (int)cur_u;
    else if (DeviceGetFanSpeed && DeviceGetFanSpeed(dev, &cur_u) == 0)
        cur_fan = (int)cur_u;
    if (cur_fan < min_fan)
        cur_fan = min_fan;
    if (cur_fan > max_fan)
        cur_fan = max_fan;
    set_gpu_fan_speed(dev, cur_fan, true);

    while (!stop_requested) {
        U temp = 0;
        int rc = DeviceGetTemperature(dev, 0, &temp);
        if (rc == 0) {
            int err = (int)temp - target_temp;
            int step = 0;
            if (err >= 10)
                step = 10;
            else if (err >= 5)
                step = 5;
            else if (err >= 2)
                step = 2;
            else if (err == 1)
                step = 1;
            else if (err <= -8)
                step = -4;
            else if (err <= -4)
                step = -2;
            else if (err <= -2)
                step = -1;
            int next_fan = cur_fan + step;
            if (next_fan < min_fan)
                next_fan = min_fan;
            if (next_fan > max_fan)
                next_fan = max_fan;
            if (next_fan != cur_fan) {
                if (set_gpu_fan_speed(dev, next_fan, true) == 0)
                    cur_fan = next_fan;
            }
        } else if (rc == 15) {
            break; /* NVML_ERROR_GPU_IS_LOST */
        }
#ifdef _WIN32
        if (WaitForSingleObject(stop_ev, 2000) != WAIT_TIMEOUT)
            break;
#else
        for (int i = 0; i < 20 && !stop_requested; ++i)
            sleep_ms(100);
#endif
    }
#ifdef _WIN32
    CloseHandle(stop_ev);
#endif
    Shutdown();
    return 0;
}

static int reset(void) {
    int error = 0;
    bool mlock_unlocked = true;
    if (!preview) {
        stop_fan_daemon(uuid);
        error |= reset_gpu_fan_speed(gpu);
        /* Clear clock offsets BEFORE unlocking clocks to avoid transient boost overshoot (Xid 13/31). */
        bool coff_ok = clear_offset(0, true) == 0;
        bool moff_ok = clear_offset(2, true) == 0;
        if (!coff_ok) {
            error = 1;
            fputs("Reset skipped core clock unlock because core offset clear failed.\n", stderr);
        } else {
            error |= clock_limit(false, 0, 0);
        }
        if (!moff_ok) {
            error = 1;
            mlock_unlocked = false;
            fputs("Reset skipped memory clock unlock because memory offset clear failed.\n",
                  stderr);
        } else if (clock_limit(true, 0, 0)) {
            error = 1;
            mlock_unlocked = false;
        }
    }
    if (mlock_unlocked) {
        if (restore()) {
            error = 1;
            if (!preview && has_journal())
                fprintf(stderr, "Recovery pending: %s\n", journal);
        }
    } else if (has_journal()) {
        fprintf(stderr, "Recovery pending: %s (memory clock remains locked)\n", journal);
    }
    if (!preview) {
        U mw;
        if (checked(DeviceGetPowerManagementDefaultLimit(gpu, &mw), "Read default power"))
            error = 1;
        else
            error |= checked(DeviceSetPowerManagementLimit(gpu, mw), "Restore default power");
    }
    if (!error)
        puts(preview ? "Would restore clocks, offsets, fan control and default power."
                     : "Restored clocks, offsets, fan control and default power.");
    return error;
}
static int check_clock(int mem, int core) {
    U m = 0, c = 0;
    for (int i = 0; i < 5; ++i) {
        sleep_ms(200);
        if (checked(DeviceGetClockInfo(gpu, 2, &m), "Read memory clock") ||
            checked(DeviceGetClockInfo(gpu, 0, &c), "Read core clock"))
            return 1;
        if (llabs((long long)m - mem) <= 2 && (!core || llabs((long long)c - core) <= 2)) {
            printf("Observed core %u MHz, memory %u MHz\n", c, m);
            return 0;
        }
    }
    fprintf(stderr,
            "Requested clocks not observed: core %u MHz, memory %u MHz. Settings remain applied.\n",
            c, m);
    return 2;
}

/* --gpu-info telemetry helpers. */
static bool read_clock_offset_quiet(Device dev, int domain_id, int *out) {
    if (DeviceGetClockOffsets) {
        Offset o = {(1u << 24) | sizeof(o), domain_id, 0, 0, 0, 0};
        if (DeviceGetClockOffsets(dev, &o) == 0) {
            if (o.value != 0) {
                *out = o.value;
                return true;
            }
            Offset o2 = {(1u << 24) | sizeof(o2), domain_id, 2, 0, 0, 0};
            if (DeviceGetClockOffsets(dev, &o2) == 0) {
                *out = o2.value;
                return true;
            }
            *out = 0;
            return true;
        }
    }
    if (domain_id == 0 && DeviceGetGpcClkVfOffset) {
        int v = 0;
        if (DeviceGetGpcClkVfOffset(dev, &v) == 0) {
            *out = v;
            return true;
        }
    }
    return false;
}

typedef struct {
    bool has_hot, has_core, has_mem;
    int hot, core, mem;
} Temps;

static void read_temps(Device dev, Temps *t) {
    memset(t, 0, sizeof(*t));
    U core_u = 0;
    if (DeviceGetTemperature && DeviceGetTemperature(dev, 0, &core_u) == 0) {
        t->has_core = true;
        t->core = (int)core_u;
    }
    if (init_rm_dev(dev, true) == 0) {
        static uint8_t therm_info[0x3bf8];
        static uint8_t therm_status[0x37f0];
        memset(therm_info, 0, sizeof(therm_info));
        int rc = control(dev, cmd_therm_info | read_flag, therm_info, sizeof(therm_info));
        if (rc == 0) {
            uint32_t mask[8];
            memcpy(mask, therm_info + 4, sizeof(mask));
            memset(therm_status, 0, sizeof(therm_status));
            memcpy(therm_status + 4, mask, sizeof(mask));
            if (control(dev, cmd_therm_status | read_flag, therm_status, sizeof(therm_status)) ==
                0) {
                for (U i = 0; i < 255; ++i) {
                    if (!(mask[i >> 5] & (1u << (i & 31))))
                        continue;
                    const uint8_t *ent = therm_info + 0x34 + i * 0x3c;
                    int32_t raw = 0;
                    memcpy(&raw, therm_status + 0x28 + i * 0x38 + 4, sizeof(raw));
                    if (raw <= 0)
                        continue;
                    int c = (raw + 128) >> 8;
                    if (c <= 0 || c >= 200)
                        continue;
                    uint8_t ch_type = ent[1];
                    if (ch_type == 0x00 && !t->has_core) {
                        t->has_core = true;
                        t->core = c;
                    } else if (ch_type == 0x01) {
                        if (!t->has_hot || c > t->hot) {
                            t->has_hot = true;
                            t->hot = c;
                        }
                    } else if (ch_type == 0x03) {
                        if (!t->has_mem || c > t->mem) {
                            t->has_mem = true;
                            t->mem = c;
                        }
                    }
                }
            }
        }
    }
    if (!t->has_mem && DeviceGetFieldValues) {
        FieldValue fv;
        memset(&fv, 0, sizeof(fv));
        fv.fieldId = 82; /* NVML_FI_DEV_MEMORY_TEMP */
        if (DeviceGetFieldValues(dev, 1, &fv) == 0 && fv.nvmlReturn == 0 && fv.value.uiVal > 0 &&
            fv.value.uiVal < 200) {
            t->has_mem = true;
            t->mem = (int)fv.value.uiVal;
        }
    }
}

typedef struct {
    char id[12];
    char name[96];
    char mem_free[24];
    char mem_total[24];
    char core[32];
    char mem[32];
    char fan[16];
    char power[24];
    char temps[64];
} InfoRow;

static void format_clock_col(U mhz, bool has_clk, bool has_off, int off, char *buf, size_t n) {
    if (!has_clk) {
        snprintf(buf, n, "N/A");
    } else if (has_off && off > 0) {
        snprintf(buf, n, "%u(+%d)", mhz, off);
    } else if (has_off && off < 0) {
        snprintf(buf, n, "%u(%d)", mhz, off);
    } else {
        snprintf(buf, n, "%u", mhz);
    }
}

static int print_gpu_info_once(const U *gpu_ids, int count, bool show_timestamp) {
    static InfoRow rows[MAX_GPUS];
    int ok_count = 0;
    if (show_timestamp) {
        time_t now = time(NULL);
        struct tm *tm_now = localtime(&now);
        char ts[32] = {0};
        if (tm_now)
            strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", tm_now);
        printf("[%s]\n", ts);
    }
    for (int i = 0; i < count; ++i) {
        InfoRow *r = &rows[i];
        memset(r, 0, sizeof(*r));
        snprintf(r->id, sizeof(r->id), "%u", gpu_ids[i]);
        Device dev = NULL;
        int hrc = DeviceGetHandleByIndex_v2(gpu_ids[i], &dev);
        if (hrc) {
            snprintf(r->name, sizeof(r->name), "Unavailable (%s)", ErrorString(hrc));
            snprintf(r->mem_free, sizeof(r->mem_free), "N/A");
            snprintf(r->mem_total, sizeof(r->mem_total), "N/A");
            snprintf(r->core, sizeof(r->core), "N/A");
            snprintf(r->mem, sizeof(r->mem), "N/A");
            snprintf(r->fan, sizeof(r->fan), "N/A");
            snprintf(r->power, sizeof(r->power), "N/A");
            snprintf(r->temps, sizeof(r->temps), "N/A");
            continue;
        }
        ++ok_count;
        if (!DeviceGetName || DeviceGetName(dev, r->name, sizeof(r->name)) != 0)
            snprintf(r->name, sizeof(r->name), "Unknown GPU");

        MemInfo mi;
        if (DeviceGetMemoryInfo && DeviceGetMemoryInfo(dev, &mi) == 0) {
            double gb = 1024.0 * 1024.0 * 1024.0;
            snprintf(r->mem_free, sizeof(r->mem_free), "%.2f GB", (double)mi.free / gb);
            snprintf(r->mem_total, sizeof(r->mem_total), "%.2f GB", (double)mi.total / gb);
        } else {
            snprintf(r->mem_free, sizeof(r->mem_free), "N/A");
            snprintf(r->mem_total, sizeof(r->mem_total), "N/A");
        }

        U cclk = 0, mclk = 0;
        bool has_cclk = DeviceGetClockInfo(dev, 0, &cclk) == 0;
        bool has_mclk = DeviceGetClockInfo(dev, 2, &mclk) == 0;
        int coff = 0, moff = 0;
        bool has_coff = read_clock_offset_quiet(dev, 0, &coff);
        bool has_moff = read_clock_offset_quiet(dev, 2, &moff);
        format_clock_col(cclk, has_cclk, has_coff, coff, r->core, sizeof(r->core));
        format_clock_col(mclk, has_mclk, has_moff, moff, r->mem, sizeof(r->mem));

        U fan = 0;
        bool has_fan = (DeviceGetFanSpeed_v2 && DeviceGetFanSpeed_v2(dev, 0, &fan) == 0) ||
                       (DeviceGetFanSpeed && DeviceGetFanSpeed(dev, &fan) == 0);
        if (has_fan)
            snprintf(r->fan, sizeof(r->fan), "%u%%", fan);
        else
            snprintf(r->fan, sizeof(r->fan), "N/A");

        U pwr = 0, plim = 0;
        bool has_pwr = DeviceGetPowerUsage && DeviceGetPowerUsage(dev, &pwr) == 0;
        bool has_plim =
            DeviceGetPowerManagementLimit && DeviceGetPowerManagementLimit(dev, &plim) == 0;
        if (has_pwr && has_plim)
            snprintf(r->power, sizeof(r->power), "%uW/%uW", (pwr + 500) / 1000,
                     (plim + 500) / 1000);
        else if (has_pwr)
            snprintf(r->power, sizeof(r->power), "%uW", (pwr + 500) / 1000);
        else
            snprintf(r->power, sizeof(r->power), "N/A");

        Temps tp;
        read_temps(dev, &tp);
        size_t pos = 0;
        if (tp.has_hot) {
            int n = snprintf(r->temps + pos, sizeof(r->temps) - pos, "%s%dC hot", pos ? ", " : "",
                             tp.hot);
            if (n > 0 && (size_t)n < sizeof(r->temps) - pos)
                pos += (size_t)n;
        }
        if (tp.has_core) {
            int n = snprintf(r->temps + pos, sizeof(r->temps) - pos, "%s%dC core", pos ? ", " : "",
                             tp.core);
            if (n > 0 && (size_t)n < sizeof(r->temps) - pos)
                pos += (size_t)n;
        }
        if (tp.has_mem) {
            int n = snprintf(r->temps + pos, sizeof(r->temps) - pos, "%s%dC mem", pos ? ", " : "",
                             tp.mem);
            if (n > 0 && (size_t)n < sizeof(r->temps) - pos)
                pos += (size_t)n;
        }
        if (!pos)
            snprintf(r->temps, sizeof(r->temps), "N/A");
    }

    static const char *headers[9] = {"ID",         "Name",      "Free",  "Total", "Core (MHz)",
                                     "Mem (MHz)",  "Fan",       "Power", "Temps"};
    int w[9];
    for (int c = 0; c < 9; ++c)
        w[c] = (int)strlen(headers[c]);
    for (int i = 0; i < count; ++i) {
        const char *cols[9] = {rows[i].id,        rows[i].name,  rows[i].mem_free,
                               rows[i].mem_total, rows[i].core,  rows[i].mem,
                               rows[i].fan,       rows[i].power, rows[i].temps};
        for (int c = 0; c < 9; ++c) {
            int len = (int)strlen(cols[c]);
            if (len > w[c])
                w[c] = len;
        }
    }

    printf("%-*s  %-*s  %-*s  %-*s  %-*s  %-*s  %-*s  %-*s  %s\n", w[0], headers[0], w[1],
           headers[1], w[2], headers[2], w[3], headers[3], w[4], headers[4], w[5], headers[5],
           w[6], headers[6], w[7], headers[7], headers[8]);
    for (int c = 0; c < 9; ++c) {
        if (c)
            fputs("  ", stdout);
        for (int k = 0; k < w[c]; ++k)
            putchar('-');
    }
    putchar('\n');
    for (int i = 0; i < count; ++i) {
        printf("%-*s  %-*s  %-*s  %-*s  %-*s  %-*s  %-*s  %-*s  %s\n", w[0], rows[i].id, w[1],
               rows[i].name, w[2], rows[i].mem_free, w[3], rows[i].mem_total, w[4], rows[i].core,
               w[5], rows[i].mem, w[6], rows[i].fan, w[7], rows[i].power, rows[i].temps);
    }
    if (show_timestamp)
        putchar('\n');
    fflush(stdout);
    return ok_count == 0 ? 1 : 0;
}

/* CLI parsing. */
enum Option {
    GPU_ID,
    POWER,
    CORE_OFFSET,
    MEMORY_OFFSET,
    CORE_LOCK,
    MEMORY_LOCK,
    FAN_SPEED,
    CHECK,
    RESET,
    GPU_INFO,
    LOOP,
    DRY,
    COUNT
};
static const char *names[COUNT] = {"--gpu-id",
                                   "--power-limit",
                                   "--core-clock-offset",
                                   "--mem-clock-offset",
                                   "--core-clock-lock",
                                   "--mem-clock-lock",
                                   "--fan-speed",
                                   "--check-memory-clock",
                                   "--oc-reset",
                                   "--gpu-info",
                                   "-l",
                                   "--dry-run"};
typedef struct {
    bool has[COUNT];
    int count[COUNT];
    int vals[COUNT][MAX_GPUS];
    bool skip[COUNT][MAX_GPUS];
    FanSpec fans[MAX_GPUS];
    int loop_sec;
} Options;

static bool is_skip_token(const char *s) {
    return !s || !s[0] || ((s[0] == 'x' || s[0] == 'X') && s[1] == '\0');
}

static bool param_active(const Options *o, int k, int pidx, int *out_val) {
    if (!o->has[k] || o->count[k] <= 0)
        return false;
    int idx = (o->count[k] == 1) ? 0 : pidx;
    if (o->skip[k][idx])
        return false;
    if (out_val)
        *out_val = o->vals[k][idx];
    return true;
}

static const FanSpec *param_active_fan(const Options *o, int pidx) {
    if (!o->has[FAN_SPEED] || o->count[FAN_SPEED] <= 0)
        return NULL;
    int idx = (o->count[FAN_SPEED] == 1) ? 0 : pidx;
    if (o->skip[FAN_SPEED][idx] || o->fans[idx].mode == FAN_NONE)
        return NULL;
    return &o->fans[idx];
}

static bool parse_int_token(const char *s, int *out) {
    if (!s || !*s)
        return false;
    errno = 0;
    char *end;
    long v = strtol(s, &end, 10);
    if (errno || *end || end == s || v < INT_MIN || v > INT_MAX)
        return false;
    *out = (int)v;
    return true;
}

static bool parse_fan_token(const char *s, FanSpec *out) {
    memset(out, 0, sizeof(*out));
    if (!s || !*s)
        return false;
    if (!strcmp(s, "auto") || !strcmp(s, "AUTO")) {
        out->mode = FAN_AUTO;
        return true;
    }
    if ((s[0] == 't' || s[0] == 'T') && s[1] == ':') {
        const char *p = s + 2;
        if (!isdigit((unsigned char)*p))
            return false;
        errno = 0;
        char *end = NULL;
        long target = strtol(p, &end, 10);
        if (errno || target <= 0 || target > 120)
            return false;
        int min_f = 0, max_f = 100;
        if (*end != '\0') {
            if (*end != '[')
                return false;
            p = end + 1;
            if (!isdigit((unsigned char)*p))
                return false;
            long lo = strtol(p, &end, 10);
            if (errno || *end != '-' || lo < 0 || lo > 100)
                return false;
            p = end + 1;
            if (!isdigit((unsigned char)*p))
                return false;
            long hi = strtol(p, &end, 10);
            if (errno || *end != ']' || end[1] != '\0' || hi < 0 || hi > 100 || lo > hi)
                return false;
            min_f = (int)lo;
            max_f = (int)hi;
        }
        out->mode = FAN_TARGET_TEMP;
        out->target = (int)target;
        out->min_speed = min_f;
        out->max_speed = max_f;
        return true;
    }
    int speed = 0;
    if (!isdigit((unsigned char)s[0]) || !parse_int_token(s, &speed) || speed < 0 || speed > 100)
        return false;
    out->mode = FAN_FIXED;
    out->speed = speed;
    return true;
}

static int parse_int_list(const char *arg, int k, Options *o) {
    if (!arg || !*arg)
        return fail("Missing integer argument.");
    bool allow_skip = (k >= POWER && k <= MEMORY_LOCK);
    const char *p = arg;
    int n = 0;
    while (true) {
        const char *comma = strchr(p, ',');
        size_t len = comma ? (size_t)(comma - p) : strlen(p);
        if (len >= 64)
            return fail("Invalid integer argument.");
        if (n >= MAX_GPUS)
            return fail("Too many comma-separated values.");
        if (len == 0) {
            if (!allow_skip)
                return fail("Invalid integer argument.");
            o->skip[k][n++] = true;
        } else {
            char tok[64];
            memcpy(tok, p, len);
            tok[len] = '\0';
            if (allow_skip && is_skip_token(tok)) {
                o->skip[k][n++] = true;
            } else {
                int v = 0;
                if (!parse_int_token(tok, &v))
                    return fail(allow_skip
                                    ? "Invalid integer argument (use 'x'/'X' or empty slot to skip a GPU)."
                                    : "Invalid integer argument.");
                if ((k == GPU_ID && v < 0) ||
                    (k != GPU_ID && k != CORE_OFFSET && k != MEMORY_OFFSET && v <= 0))
                    return fail(allow_skip
                                    ? "Invalid integer argument (value must be > 0; use 'x'/'X' or empty slot to skip)."
                                    : "Invalid integer argument.");
                if (k == GPU_ID) {
                    for (int j = 0; j < n; ++j)
                        if (o->vals[k][j] == v)
                            return fail("Duplicate GPU index in --gpu-id.");
                }
                o->vals[k][n++] = v;
            }
        }
        if (!comma)
            break;
        p = comma + 1;
    }
    o->count[k] = n;
    return 0;
}

static int parse_fan_list(const char *arg, Options *o) {
    if (!arg || !*arg)
        return fail("Missing fan speed argument.");
    const char *p = arg;
    int n = 0;
    while (true) {
        const char *comma = strchr(p, ',');
        size_t len = comma ? (size_t)(comma - p) : strlen(p);
        if (len >= 64)
            return fail("Invalid fan speed argument (expected 0..100, auto, t:TEMP[MIN-MAX], or x/empty to skip).");
        if (n >= MAX_GPUS)
            return fail("Too many comma-separated values.");
        if (len == 0) {
            o->skip[FAN_SPEED][n] = true;
            o->fans[n].mode = FAN_NONE;
            ++n;
        } else {
            char tok[64];
            memcpy(tok, p, len);
            tok[len] = '\0';
            if (is_skip_token(tok)) {
                o->skip[FAN_SPEED][n] = true;
                o->fans[n].mode = FAN_NONE;
                ++n;
            } else {
                if (!parse_fan_token(tok, &o->fans[n]))
                    return fail("Invalid fan speed argument (expected 0..100, auto, t:TEMP[MIN-MAX], or x/empty to skip).");
                ++n;
            }
        }
        if (!comma)
            break;
        p = comma + 1;
    }
    o->count[FAN_SPEED] = n;
    return 0;
}

static int parse(int argc, char **argv, Options *o) {
    o->loop_sec = 5;
    for (int i = 1; i < argc; ++i) {
        int k = 0;
        while (k < COUNT && strcmp(argv[i], names[k]))
            ++k;
        if (k == COUNT || o->has[k])
            return fail("Unknown or duplicate option (see --help).");
        o->has[k] = true;
        if (k == RESET || k == GPU_INFO || k == DRY)
            continue;
        if (k == LOOP) {
            if (i + 1 < argc && strncmp(argv[i + 1], "--", 2) != 0 &&
                strcmp(argv[i + 1], "-l") != 0) {
                int sec = 0;
                if (!parse_int_token(argv[++i], &sec) || sec <= 0)
                    return fail("Invalid interval for -l (must be a positive integer in seconds).");
                o->loop_sec = sec;
            }
            continue;
        }
        if (++i >= argc || !argv[i][0])
            return fail(k == FAN_SPEED ? "Missing fan speed argument." : "Missing integer argument.");
        if (k == FAN_SPEED) {
            if (parse_fan_list(argv[i], o))
                return 1;
        } else {
            if (parse_int_list(argv[i], k, o))
                return 1;
        }
    }

    bool tune = false;
    int multi_count = 0;
    for (int i = POWER; i <= FAN_SPEED; ++i) {
        if (!o->has[i])
            continue;
        tune = true;
        if (o->count[i] > 1) {
            if (multi_count == 0)
                multi_count = o->count[i];
            else if (o->count[i] != multi_count)
                return fail("All multi-GPU overclocking parameters must have the same number of elements (or 1 to apply to all GPUs).");
        }
    }
    int mode_count = (int)tune + (int)o->has[CHECK] + (int)o->has[RESET] + (int)o->has[GPU_INFO];
    if (mode_count != 1)
        return fail("Choose tuning options, --oc-reset, --check-memory-clock, or --gpu-info.");
    if (o->has[DRY] && (o->has[CHECK] || o->has[GPU_INFO]))
        return fail("--dry-run can only be used with tuning options or --oc-reset.");
    if (o->has[LOOP] && !o->has[GPU_INFO])
        return fail("-l can only be used with --gpu-info.");
    if (o->has[GPU_ID]) {
        if (tune && multi_count > 0 && o->count[GPU_ID] != multi_count)
            return fail("Number of --gpu-id entries does not match overclocking parameter count.");
        if (o->has[CHECK] && o->count[CHECK] > 1 && o->count[GPU_ID] != o->count[CHECK])
            return fail("Number of --gpu-id entries does not match --check-memory-clock count.");
    }
    return 0;
}

static int resolve_targets(const Options *o, U total_gpus, U *gpu_ids, int *param_idx, int *out_n) {
    if (total_gpus == 0)
        return fail("No NVIDIA GPUs found.");
    if (total_gpus > MAX_GPUS)
        total_gpus = MAX_GPUS;

    int param_count = 0;
    if (o->has[CHECK]) {
        param_count = o->count[CHECK];
    } else {
        for (int i = POWER; i <= FAN_SPEED; ++i) {
            if (o->has[i] && o->count[i] > param_count)
                param_count = o->count[i];
        }
    }

    if (o->has[GPU_ID]) {
        int n = o->count[GPU_ID];
        for (int i = 0; i < n; ++i) {
            if ((U)o->vals[GPU_ID][i] >= total_gpus) {
                fprintf(stderr, "GPU index %d out of range (available: 0..%u).\n",
                        o->vals[GPU_ID][i], total_gpus - 1);
                return 1;
            }
            gpu_ids[i] = (U)o->vals[GPU_ID][i];
            param_idx[i] = i;
        }
        *out_n = n;
        return 0;
    }

    if (o->has[RESET] || o->has[GPU_INFO] || param_count == 1) {
        for (U i = 0; i < total_gpus; ++i) {
            gpu_ids[i] = i;
            param_idx[i] = 0;
        }
        *out_n = (int)total_gpus;
        return 0;
    }

    if ((U)param_count > total_gpus) {
        fprintf(stderr, "Parameter count (%d) exceeds available GPUs (%u).\n", param_count,
                total_gpus);
        return 1;
    }
    for (int i = 0; i < param_count; ++i) {
        gpu_ids[i] = (U)i;
        param_idx[i] = i;
    }
    *out_n = param_count;
    return 0;
}

typedef struct {
    bool pl_applied;
    bool have_prev_mw;
    U prev_mw;
    bool clock_applied;
    bool coff_touched;
    bool mem_prepared;
    bool mlock_applied;
    bool moff_touched;
    bool fan_touched;
} AppliedState;

static void rollback_gpu(const AppliedState *st) {
    if (preview)
        return;
    if (!st->pl_applied && !st->clock_applied && !st->coff_touched &&
        !st->mem_prepared && !st->mlock_applied && !st->moff_touched && !st->fan_touched)
        return;
    if (st->fan_touched)
        (void)reset_gpu_fan_speed(gpu);
    bool coff_cleared = true;
    if ((st->coff_touched || st->clock_applied) && clear_offset(0, !st->coff_touched))
        coff_cleared = false;
    bool moff_cleared = true;
    if ((st->moff_touched || st->mlock_applied) && clear_offset(2, !st->moff_touched))
        moff_cleared = false;
    if (st->clock_applied) {
        if (coff_cleared)
            (void)clock_limit(false, 0, 0);
        else
            fputs("Rollback skipped core clock unlock because core offset clear failed.\n", stderr);
    }
    bool mlock_unlocked = true;
    if (st->mlock_applied) {
        if (moff_cleared) {
            if (clock_limit(true, 0, 0))
                mlock_unlocked = false;
        } else {
            mlock_unlocked = false;
            fputs("Rollback skipped memory clock unlock because memory offset clear failed.\n",
                  stderr);
        }
    }
    if (st->mem_prepared || st->mlock_applied) {
        if (mlock_unlocked) {
            if (restore())
                fprintf(stderr, "Recovery pending: %s\n", journal);
        } else if (has_journal()) {
            fprintf(stderr, "Recovery pending: %s (memory clock remains locked)\n", journal);
        }
    }
    if (st->pl_applied) {
        U restore_mw = 0;
        if (st->have_prev_mw) {
            restore_mw = st->prev_mw;
        } else if (checked(DeviceGetPowerManagementDefaultLimit(gpu, &restore_mw),
                           "Read default power")) {
            restore_mw = 0;
        }
        if (restore_mw)
            (void)checked(DeviceSetPowerManagementLimit(gpu, restore_mw), "Restore power");
    }
}

static int execute_gpu(const Options *o, U gpu_index, int pidx) {
    int hrc = DeviceGetHandleByIndex_v2(gpu_index, &gpu);
    if (hrc) {
        fprintf(stderr, "GPU %u: %s (%d)\n", gpu_index, ErrorString(hrc), hrc);
        return 1;
    }
    preview = o->has[DRY];
    printf("GPU %u%s\n", gpu_index, preview ? " (dry run)" : "");
    if (o->has[CHECK])
        return check_clock(o->vals[CHECK][o->count[CHECK] == 1 ? 0 : pidx], 0);
    if (o->has[RESET]) {
        if (prepare_files())
            return 1;
        int rc = reset();
        release_lock();
        return rc;
    }

    int v_power = 0, v_coff = 0, v_moff = 0, v_clock = 0, v_mlock = 0;
    bool has_power = param_active(o, POWER, pidx, &v_power);
    bool has_coff  = param_active(o, CORE_OFFSET, pidx, &v_coff);
    bool has_moff  = param_active(o, MEMORY_OFFSET, pidx, &v_moff);
    bool has_clock = param_active(o, CORE_LOCK, pidx, &v_clock);
    bool has_mlock = param_active(o, MEMORY_LOCK, pidx, &v_mlock);
    const FanSpec *fs = param_active_fan(o, pidx);
    if (!has_power && !has_coff && !has_moff && !has_clock && !has_mlock && !fs) {
        puts("(skipped)");
        return 0;
    }

    if (prepare_files())
        return 1;

    U mw = 0;
    if (has_power) {
        U min, max;
        if (checked(DeviceGetPowerManagementLimitConstraints(gpu, &min, &max), "Power limits")) {
            release_lock();
            return 1;
        }
        uint64_t requested = (uint64_t)v_power * 1000;
        if (requested < min || requested > max) {
            release_lock();
            return fail("Power outside driver limits.");
        }
        mw = (U)requested;
    }
    if (has_coff && offset(0, v_coff, false)) {
        release_lock();
        return 1;
    }
    if (has_moff && offset(2, v_moff, false)) {
        release_lock();
        return 1;
    }
    if (fs) {
        if ((fs->mode == FAN_FIXED || fs->mode == FAN_TARGET_TEMP) && !DeviceSetFanSpeed_v2) {
            release_lock();
            return fail("Fan speed API unavailable.");
        }
        if (fs->mode == FAN_TARGET_TEMP && !DeviceGetTemperature) {
            release_lock();
            return fail("Temperature API unavailable for target-temperature fan control.");
        }
    }

    AppliedState applied = {0};
    if (!preview) {
        if (mw) {
            if (DeviceGetPowerManagementLimit &&
                DeviceGetPowerManagementLimit(gpu, &applied.prev_mw) == 0 && applied.prev_mw > 0)
                applied.have_prev_mw = true;
            if (checked(DeviceSetPowerManagementLimit(gpu, mw), "Set power")) {
                release_lock();
                return 1;
            }
            applied.pl_applied = true;
        }
        /* Apply core clock lock BEFORE core offset so live-loaded GPUs never spike into
           unstable unlocked boost points during OC application (prevents Xid 13/31). */
        if (has_clock) {
            if (clock_limit(false, (U)v_clock, (U)v_clock)) {
                rollback_gpu(&applied);
                release_lock();
                return 1;
            }
            applied.clock_applied = true;
        }
        if (has_coff) {
            applied.coff_touched = true;
            if (offset(0, v_coff, true)) {
                rollback_gpu(&applied);
                release_lock();
                return 1;
            }
        }
    }
    if (has_mlock) {
        U mem = (U)v_mlock;
        bool pstate_modified = false;
        if (prepare_memory(mem, &pstate_modified)) {
            rollback_gpu(&applied);
            release_lock();
            return 1;
        }
        if (!preview) {
            applied.mem_prepared = pstate_modified;
            if (clock_limit(true, mem == 405 ? 100 : mem, mem)) {
                rollback_gpu(&applied);
                release_lock();
                return 1;
            }
            applied.mlock_applied = true;
        }
    }
    /* Apply memory clock offset AFTER memory clock lock so live-loaded GPUs do not
       briefly apply a positive offset onto unlocked stock memory P-states. */
    if (!preview && has_moff) {
        applied.moff_touched = true;
        if (offset(2, v_moff, true)) {
            rollback_gpu(&applied);
            release_lock();
            return 1;
        }
    }
    if (fs && !preview) {
        if (fs->mode == FAN_FIXED) {
            stop_fan_daemon(uuid);
            applied.fan_touched = true;
            if (set_gpu_fan_speed(gpu, fs->speed, false)) {
                rollback_gpu(&applied);
                release_lock();
                return 1;
            }
        } else if (fs->mode == FAN_AUTO) {
            stop_fan_daemon(uuid);
            if (reset_gpu_fan_speed(gpu)) {
                rollback_gpu(&applied);
                release_lock();
                return 1;
            }
        } else if (fs->mode == FAN_TARGET_TEMP) {
            applied.fan_touched = true;
            if (start_fan_daemon(gpu_index, uuid, fs)) {
                rollback_gpu(&applied);
                release_lock();
                return 1;
            }
        }
    }

    for (int i = POWER; i <= MEMORY_LOCK; ++i) {
        int val = 0;
        if (param_active(o, i, pidx, &val))
            printf("%s %d\n", names[i], val);
    }
    if (fs) {
        char fbuf[48];
        format_fan_spec(fs, fbuf, sizeof(fbuf));
        printf("%s %s\n", names[FAN_SPEED], fbuf);
    }

    int rc = 0;
    if (!preview && has_mlock)
        rc = check_clock(v_mlock, has_clock ? v_clock : 0);
    release_lock();
    return rc;
}

static int prevalidate_gpu(const Options *o, U gpu_index, int pidx) {
    int v_power = 0, v_coff = 0, v_moff = 0, v_clock = 0, v_mlock = 0;
    bool has_power = param_active(o, POWER, pidx, &v_power);
    bool has_coff  = param_active(o, CORE_OFFSET, pidx, &v_coff);
    bool has_moff  = param_active(o, MEMORY_OFFSET, pidx, &v_moff);
    bool has_clock = param_active(o, CORE_LOCK, pidx, &v_clock);
    bool has_mlock = param_active(o, MEMORY_LOCK, pidx, &v_mlock);
    const FanSpec *fs = param_active_fan(o, pidx);
    if (!has_power && !has_coff && !has_moff && !has_clock && !has_mlock && !fs)
        return 0;

    int hrc = DeviceGetHandleByIndex_v2(gpu_index, &gpu);
    if (hrc) {
        fprintf(stderr, "GPU %u: %s (%d)\n", gpu_index, ErrorString(hrc), hrc);
        return 1;
    }
    if (has_power) {
        U min, max;
        if (checked(DeviceGetPowerManagementLimitConstraints(gpu, &min, &max), "Power limits"))
            return 1;
        uint64_t requested = (uint64_t)v_power * 1000;
        if (requested < min || requested > max) {
            fprintf(stderr, "GPU %u: Power outside driver limits.\n", gpu_index);
            return 1;
        }
    }
    if (has_coff && offset(0, v_coff, false))
        return 1;
    if (has_moff && offset(2, v_moff, false))
        return 1;
    if (fs) {
        if ((fs->mode == FAN_FIXED || fs->mode == FAN_TARGET_TEMP) && !DeviceSetFanSpeed_v2)
            return fail("Fan speed API unavailable.");
        if (fs->mode == FAN_TARGET_TEMP && !DeviceGetTemperature)
            return fail("Temperature API unavailable for target-temperature fan control.");
    }
    return 0;
}

static int execute(const Options *o) {
    preview = o->has[DRY];
    U total_gpus = 0;
    if (checked(DeviceGetCount_v2(&total_gpus), "GPU count"))
        return 1;
    U gpu_ids[MAX_GPUS];
    int param_idx[MAX_GPUS];
    int target_n = 0;
    if (resolve_targets(o, total_gpus, gpu_ids, param_idx, &target_n))
        return 1;

    if (o->has[GPU_INFO]) {
        if (!o->has[LOOP])
            return print_gpu_info_once(gpu_ids, target_n, false);
        install_signal_handlers();
        while (!stop_requested) {
            if (print_gpu_info_once(gpu_ids, target_n, true))
                return 1;
            int ticks = o->loop_sec * 10;
            for (int t = 0; t < ticks && !stop_requested; ++t)
                sleep_ms(100);
        }
        return 0;
    }

    if (!o->has[CHECK] && !o->has[RESET] && !o->has[DRY] && target_n > 1) {
        for (int i = 0; i < target_n; ++i)
            if (prevalidate_gpu(o, gpu_ids[i], param_idx[i]))
                return 1;
    }

    int final_status = 0;
    bool continue_on_error = o->has[RESET] || o->has[CHECK] || o->has[DRY];
    for (int i = 0; i < target_n; ++i) {
        int rc = execute_gpu(o, gpu_ids[i], param_idx[i]);
        if (rc == 1) {
            final_status = 1;
            if (!continue_on_error)
                return 1;
        } else if (rc != 0 && final_status == 0) {
            final_status = rc;
        }
    }
    return final_status;
}

int main(int argc, char **argv) {
    if (argc >= 2 && !strcmp(argv[1], "--_fan-daemon"))
        return run_fan_daemon(argc, argv);

    bool help = argc == 1;
    for (int i = 1; i < argc; ++i)
        help |= !strcmp(argv[i], "--help") || !strcmp(argv[i], "-h");
    if (help) {
        puts("gpu-oc [--gpu-id INDEX[,INDEX...]] [--core-clock-offset MHz,...] [--core-clock-lock MHz,...]\n"
             "       [--mem-clock-offset MHz,...] [--mem-clock-lock MHz,...] [--power-limit W,...]\n"
             "       [--fan-speed SPEC,...] [--dry-run]\n"
             "gpu-oc [--gpu-id INDEX[,INDEX...]] --oc-reset [--dry-run]\n"
             "gpu-oc [--gpu-id INDEX[,INDEX...]] --check-memory-clock MHz[,MHz...]\n"
             "gpu-oc [--gpu-id INDEX[,INDEX...]] --gpu-info [-l [SECONDS]]\n"
             "\n"
             "Fan speed SPEC: 0..100 (fixed %), auto, or t:TEMP[MIN-MAX] (e.g. t:60[25-75]).\n"
             "Per-GPU skip: use x/X or an empty slot (e.g. --mem-clock-lock 5001,x or --core-clock-offset ,150).\n"
             "Without --gpu-id: 1 value applies to all GPUs; n values apply to GPU 0..n-1.\n"
             "Writes require administrator/root privileges.");
        return 0;
    }
    Options o = {0};
    if (parse(argc, argv, &o) || load_driver() || checked(Init_v2(), "Initialize NVML"))
        return 1;
    int status = execute(&o);
    if (status && !o.has[DRY] && !o.has[CHECK] && !o.has[GPU_INFO] && !o.has[RESET])
        fputs("Review previous settings; use --oc-reset to recover.\n", stderr);
    Shutdown();
    return status;
}
