/* gpu-oc: native x64 CLI. NVIDIA GPU clock and power control. */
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
#include <dlfcn.h>
#include <time.h>
#define flush_disk(f) fsync(fileno(f))
#endif

typedef uint32_t U;
typedef void *Device;
typedef struct {
    U version;
    int domain, state, value, min, max;
} Offset;
typedef struct {
    U version, mask, index, slot, layout, min, max, nom, applied, id;
} Record;
static Device gpu;
static bool preview;
static char directory[1024], journal[1200], uuid[96];

#define API(ret, name, params) static ret(*name) params
API(int, Init_v2, (void));
API(int, Shutdown, (void));
API(const char *, ErrorString, (int));
API(int, DeviceGetHandleByIndex_v2, (U, Device *));
API(int, DeviceGetUUID, (Device, char *, U));
API(int, DeviceGetArchitecture, (Device, U *));
API(int, DeviceGetPowerManagementLimitConstraints, (Device, U *, U *));
API(int, DeviceGetPowerManagementDefaultLimit, (Device, U *));
API(int, DeviceSetPowerManagementLimit, (Device, U));
API(int, DeviceGetClockOffsets, (Device, Offset *));
API(int, DeviceSetClockOffsets, (Device, Offset *));
API(int, DeviceGetClockInfo, (Device, int, U *));
API(int, DeviceGetMinMaxClockOfPState, (Device, int, int, U *, U *));
API(int, DeviceSetMemoryLockedClocks, (Device, U, U));
API(int, DeviceSetGpuLockedClocks, (Device, U, U));
API(int, DeviceResetMemoryLockedClocks, (Device));
API(int, DeviceResetGpuLockedClocks, (Device));
API(int, InternalGetExportTable, (const unsigned char **, const unsigned char *));
API(int, control, (Device, U, U *, U));

static int fail(const char *s) {
    fprintf(stderr, "%s\n", s);
    return 1;
}
static int checked(int rc, const char *s) {
    if (rc)
        fprintf(stderr, "%s: %s (%d)\n", s, ErrorString(rc), rc);
    return rc != 0;
}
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
    REQUIRED(DeviceGetHandleByIndex_v2);
    REQUIRED(DeviceGetUUID);
    REQUIRED(DeviceGetClockInfo);
    REQUIRED(DeviceGetPowerManagementLimitConstraints);
    REQUIRED(DeviceGetPowerManagementDefaultLimit);
    REQUIRED(DeviceSetPowerManagementLimit);
    LOAD(DeviceGetClockOffsets);
    LOAD(DeviceSetClockOffsets);
    LOAD(DeviceGetArchitecture);
    LOAD(DeviceGetMinMaxClockOfPState);
    LOAD(InternalGetExportTable);
    LOAD(DeviceSetMemoryLockedClocks);
    LOAD(DeviceSetGpuLockedClocks);
    LOAD(DeviceResetMemoryLockedClocks);
    LOAD(DeviceResetGpuLockedClocks);
    return 0;
}

/* Context is per invocation: exactly one GPU, identified by its driver UUID. */
static int prepare_files(void) {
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
    HANDLE lock = CreateMutexA(NULL, FALSE, name);
    DWORD wait = lock ? WaitForSingleObject(lock, 0) : WAIT_FAILED;
    if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED)
        return fail("GPU lock unavailable.");
#else
    strcpy(directory, "/var/lib/GpuOc");
#endif
    snprintf(journal, sizeof(journal), "%s/p5_%s.state", directory, uuid);
    if (!preview) {
#ifdef _WIN32
        if (!CreateDirectoryA(directory, NULL) && GetLastError() != ERROR_ALREADY_EXISTS)
            return fail("Cannot create recovery directory.");
#else
        if (mkdir(directory, 0700) && errno != EEXIST)
            return fail("Cannot create recovery directory (run as root).");
        struct stat st;
        if (lstat(directory, &st) || !S_ISDIR(st.st_mode) || st.st_uid || (st.st_mode & 0022))
            return fail("Unsafe recovery directory permissions.");
        char path[1200];
        snprintf(path, sizeof(path), "%s/%s.lock", directory, uuid);
        int fd = open(path, O_NOFOLLOW | O_CREAT | O_RDWR, 0600);
        if (fd < 0 || flock(fd, LOCK_EX | LOCK_NB))
            return fail("GPU lock unavailable.");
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
               cmd_set = 0x208020aa;
static bool retryable(int rc) { return rc == 2 || rc == 3 || rc == 25; }
static int domain(U public_id, Domain *out) {
    U b[130] = {0, 1, public_id};
    int rc = control(gpu, cmd_domain | read_flag, b, sizeof(b));
    if (rc)
        return rc;
    if (b[1] != 1 || b[2] != public_id || !b[3] || !b[5])
        return 2;
    out->id = b[3];
    out->scale = b[5];
    return 0;
}
static int init_rm(void) {
    static const unsigned char guid[] = {0xc4, 0xfe, 0x3e, 0x6c, 0xc9, 0x8f, 0x6c, 0x4e,
                                         0xa3, 0x27, 0xee, 0x69, 0x6e, 0x12, 0xf7, 0xc4};
    if (control)
        return 0;
    const unsigned char *exports = NULL;
    if (!InternalGetExportTable)
        return fail("RM interface unavailable.");
    if (checked(InternalGetExportTable(&exports, guid), "NVML export table"))
        return 1;
    uint64_t size = 0;
    if (exports)
        memcpy(&size, exports, sizeof(size));
    if (sizeof(void *) != 8 || size < 0x108)
        return fail("Unsupported RM export table.");
    memcpy(&control, exports + 0x100, sizeof(control));
    if (!control)
        return fail("Missing RM control.");
    Domain mem;
    read_flag = 0x8000;
    int rc = domain(4, &mem);
    if (retryable(rc)) {
        read_flag = 0;
        rc = domain(4, &mem);
    }
    if (rc)
        control = NULL;
    write_flag = read_flag ? 0xc000 : 0;
    return checked(rc, "RM clock domain");
}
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
static int prepare_memory(U mhz) {
    /* Always resolve an earlier transaction before selecting the next slot. */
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
static int reset(void) {
    int error = 0;
    if (!preview) {
        error |= clock_limit(false, 0, 0);
        error |= clock_limit(true, 0, 0);
    }
    error |= restore();
    if (!preview) {
        error |= offset(0, 0, true);
        error |= offset(2, 0, true);
        U mw;
        if (checked(DeviceGetPowerManagementDefaultLimit(gpu, &mw), "Read default power"))
            error = 1;
        else
            error |= checked(DeviceSetPowerManagementLimit(gpu, mw), "Restore default power");
    }
    if (!error)
        puts(preview ? "Would restore clocks, offsets and default power."
                     : "Restored clocks, offsets and default power.");
    return error;
}
static int check_clock(int mem, int core) {
    U m = 0, c = 0;
    for (int i = 0; i < 5; ++i) {
#ifdef _WIN32
        Sleep(200);
#else
        struct timespec delay = {0, 200000000};
        nanosleep(&delay, NULL);
#endif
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
enum Option {
    GPU,
    POWER,
    CORE_OFFSET,
    MEMORY_OFFSET,
    CORE_LOCK,
    MEMORY_LOCK,
    CHECK,
    RESET,
    DRY,
    COUNT
};
static const char *names[COUNT] = {"--gpu",
                                   "--power-limit",
                                   "--core-clock-offset",
                                   "--mem-clock-offset",
                                   "--core-clock-lock",
                                   "--mem-clock-lock",
                                   "--check-memory-clock",
                                   "--oc-reset",
                                   "--dry-run"};
typedef struct {
    bool has[COUNT];
    int val[COUNT];
} Options;
static int parse(int argc, char **argv, Options *o) {
    for (int i = 1; i < argc; ++i) {
        int k = 0;
        while (k < COUNT && strcmp(argv[i], names[k]))
            ++k;
        if (k == COUNT || o->has[k])
            return fail("Unknown or duplicate option (see --help).");
        o->has[k] = true;
        if (k >= RESET)
            continue;
        if (++i >= argc || !argv[i][0])
            return fail("Missing integer argument.");
        errno = 0;
        char *end;
        long v = strtol(argv[i], &end, 10);
        if (errno || *end || v < INT_MIN || v > INT_MAX || (k == GPU && v < 0) ||
            (k != GPU && k != CORE_OFFSET && k != MEMORY_OFFSET && v <= 0))
            return fail("Invalid integer argument.");
        o->val[k] = (int)v;
    }
    bool tune = false;
    for (int i = POWER; i <= MEMORY_LOCK; ++i)
        tune |= o->has[i];
    if ((int)tune + o->has[CHECK] + o->has[RESET] != 1 || (o->has[CHECK] && o->has[DRY]))
        return fail("Choose tuning options, --oc-reset, or --check-memory-clock.");
    return 0;
}
static int execute(Options *o) {
    int *v = o->val;
    if (checked(DeviceGetHandleByIndex_v2((U)v[GPU], &gpu), "GPU index"))
        return 1;
    preview = o->has[DRY];
    printf("GPU %d%s\n", v[GPU], preview ? " (dry run)" : "");
    if (o->has[CHECK])
        return check_clock(v[CHECK], 0);
    if (prepare_files())
        return 1;
    if (o->has[RESET])
        return reset();
    U mw = 0;
    if (o->has[POWER]) {
        U min, max;
        if (checked(DeviceGetPowerManagementLimitConstraints(gpu, &min, &max), "Power limits"))
            return 1;
        uint64_t requested = (uint64_t)v[POWER] * 1000;
        if (requested < min || requested > max)
            return fail("Power outside driver limits.");
        mw = (U)requested;
    }
    if (o->has[CORE_OFFSET] && offset(0, v[CORE_OFFSET], false))
        return 1;
    if (o->has[MEMORY_OFFSET] && offset(2, v[MEMORY_OFFSET], false))
        return 1;
    if (!preview) {
        if (mw && checked(DeviceSetPowerManagementLimit(gpu, mw), "Set power"))
            return 1;
        if (o->has[CORE_OFFSET] && offset(0, v[CORE_OFFSET], true))
            return 1;
        if (o->has[MEMORY_OFFSET] && offset(2, v[MEMORY_OFFSET], true))
            return 1;
        if (o->has[CORE_LOCK] && clock_limit(false, v[CORE_LOCK], v[CORE_LOCK]))
            return 1;
    }
    if (o->has[MEMORY_LOCK]) {
        U mem = (U)v[MEMORY_LOCK];
        if (prepare_memory(mem))
            return 1;
        if (!preview && clock_limit(true, mem == 405 ? 100 : mem, mem)) {
            if (restore())
                fprintf(stderr, "Recovery pending: %s\n", journal);
            return 1;
        }
    }
    for (int i = POWER; i <= MEMORY_LOCK; ++i)
        if (o->has[i])
            printf("%s %d\n", names[i], v[i]);
    if (!preview && o->has[MEMORY_LOCK])
        return check_clock(v[MEMORY_LOCK], v[CORE_LOCK]);
    return 0;
}
int main(int argc, char **argv) {
    bool help = argc == 1;
    for (int i = 1; i < argc; ++i)
        help |= !strcmp(argv[i], "--help");
    if (help) {
        puts(
            "gpu-oc [--gpu INDEX] [--core-clock-offset MHz] [--core-clock-lock MHz]\n"
            "       [--mem-clock-offset MHz] [--mem-clock-lock MHz] [--power-limit W] [--dry-run]\n"
            "gpu-oc [--gpu INDEX] --oc-reset [--dry-run]\n"
            "gpu-oc [--gpu INDEX] --check-memory-clock MHz\n"
            "Default GPU: 0. Writes require administrator/root privileges.");
        return 0;
    }
    Options o = {0};
    if (parse(argc, argv, &o) || load_driver() || checked(Init_v2(), "Initialize NVML"))
        return 1;
    int status = execute(&o);
    if (status && !preview && !o.has[CHECK])
        fputs("Review previous settings; use --oc-reset to recover.\n", stderr);
    Shutdown();
    return status;
}
