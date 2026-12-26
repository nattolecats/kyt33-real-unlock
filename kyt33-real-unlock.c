/*
 * kyt33-real-unlock: turns the provisional ("fake") bootloader unlock of a
 * KYT33 into the real one, and back.
 *
 * The bootloader decides like this:
 *   partition "keymaster" exists  -> the state in RPMB counts     (real)
 *   it was renamed to "keymastex" -> the state in devinfo counts  (fake)
 * With the real name it also closes the RPMB state before it starts Android.
 * So the state can be written only while the phone runs with the fake unlock.
 *
 * Rule for every single write in here: if the power fails right after it, the
 * next boot must still be unlocked. See next_boot_ok().
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#ifndef MOCK
#include <linux/major.h>
#include <linux/mmc/ioctl.h>
#include <sys/system_properties.h>
#endif

#define REAL_NAME "keymaster"
#define FAKE_NAME "keymastex"
#define GPT_LEN 20480 /* 34 sectors, rounded up to 4 KiB */
#define INFO_LEN 4096
#define MAGIC "ANDROID-BOOT!"
#define OFF_UNLOCKED 16
#define OFF_CRITICAL 24
#define CMD_READ 0x202
#define CMD_WRITE 0x203

enum { EXIT_DONE = 0, EXIT_STOP = 1, EXIT_USAGE = 2, EXIT_REBOOT = 10 };

static uint8_t gpt[GPT_LEN] __attribute__((aligned(4096)));
static uint8_t io[GPT_LEN] __attribute__((aligned(4096)));
static uint8_t image[4 << 20] __attribute__((aligned(4096)));
static char workdir[256];
static int disk = -1, wrote;

static uint32_t g32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t g64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static void p32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

static void cleanup(void);
static void stop(const char *f, ...) __attribute__((noreturn, format(printf, 1, 2)));
static void stop(const char *f, ...) {
    va_list a;
    va_start(a, f);
    printf("STOP: ");
    vprintf(f, a);
    va_end(a);
    printf("\n%s\n", wrote ? "Do not restart before you have read the messages above."
                           : "Nothing was changed.");
    cleanup();
    exit(EXIT_STOP);
}

/* ---- the phone; the tests bring their own version of this part ---- */
#ifndef MOCK
static const char *disk_path(void) { return "/dev/block/mmcblk0"; }
static void read_file(const char *path, char *b, size_t n) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t r = fd < 0 ? 0 : read(fd, b, n - 1);
    if (fd >= 0) close(fd);
    b[r > 0 ? r : 0] = 0;
}
static void cmdline(char *b, size_t n) { read_file("/proc/cmdline", b, n); }
static int is_kyt33(void) {
    char v[PROP_VALUE_MAX] = "";
    __system_property_get("ro.product.device", v);
    return !strcasecmp(v, "kyt33");
}
static int battery(void) {
    char b[16];
    read_file("/sys/class/power_supply/battery/capacity", b, sizeof(b));
    return b[0] ? atoi(b) : -1;
}
static ssize_t disk_pwrite(const void *b, size_t n, off64_t o) { return pwrite64(disk, b, n, o); }

/* The app is called through the vendor library, storage access goes through qseecomd */
struct ion_allocation_data { size_t len, align; unsigned int heap_id_mask, flags; int handle; };
struct ion_fd_data { int handle, fd; };
#define ION_IOC_ALLOC _IOWR('I', 0, struct ion_allocation_data)
#define ION_IOC_SHARE _IOWR('I', 4, struct ion_fd_data)
#define ION_QSECOM_HEAP_ID 27
struct QSEECom_handle { unsigned char *ion_sbuffer; };
struct QSEECom_ion_fd_info { struct { int32_t fd; uint32_t cmd_buf_offset; } data[4]; };
static int (*q_start)(struct QSEECom_handle **, const char *, const char *, uint32_t);
static int (*q_stop)(struct QSEECom_handle **);
static int (*q_bw)(struct QSEECom_handle *, int);
static int (*q_cmd)(struct QSEECom_handle *, void *, uint32_t, void *, uint32_t, struct QSEECom_ion_fd_info *);
static uint8_t *shared;
static int shared_fd = -1;

/* Reads the write counter only. The key is one-time, so never go on without one. */
static int rpmb_has_key(void) {
    static uint8_t req[512], rsp[512];
    struct mmc_ioc_rpmb { struct mmc_ioc_cmd c[3]; } m;
    int fd = open("/dev/block/mmcblk0rpmb", O_RDWR | O_CLOEXEC);
    if (fd < 0) return 0;
    memset(&m, 0, sizeof(m));
    req[511] = 2;
    m.c[0].write_flag = 1;
    m.c[0].opcode = 25;
    m.c[1].opcode = 18;
    for (int i = 0; i < 2; i++) {
        m.c[i].flags = 0x35; /* R1, data transfer */
        m.c[i].blksz = 512;
        m.c[i].blocks = 1;
        m.c[i].data_ptr = (uintptr_t)(i ? rsp : req);
    }
    int r = ioctl(fd, _IOWR(MMC_BLOCK_MAJOR, 0, struct mmc_ioc_rpmb), &m);
    close(fd);
    return !r && rsp[510] == 2 && rsp[511] == 0 && rsp[508] == 0 && (rsp[509] & 0x7f) == 0;
}

static void app_prepare(void) {
    if (shared) return;
    void *l = dlopen("/vendor/lib64/libQSEEComAPI.so", RTLD_NOW);
    if (!l) stop("no access to the secure side (%s). Run this in Android, not in recovery", dlerror());
    q_start = (int (*)(struct QSEECom_handle **, const char *, const char *, uint32_t))dlsym(l, "QSEECom_start_app");
    q_stop = (int (*)(struct QSEECom_handle **))dlsym(l, "QSEECom_shutdown_app");
    q_bw = (int (*)(struct QSEECom_handle *, int))dlsym(l, "QSEECom_set_bandwidth");
    q_cmd = (int (*)(struct QSEECom_handle *, void *, uint32_t, void *, uint32_t, struct QSEECom_ion_fd_info *))
            dlsym(l, "QSEECom_send_modified_cmd");
    if (!q_start || !q_stop || !q_bw || !q_cmd) stop("libQSEEComAPI is not usable");
    char v[PROP_VALUE_MAX] = "";
    __system_property_get("sys.listeners.registered", v);
    if (strcmp(v, "true")) stop("qseecomd is not ready. Run this in Android, not in recovery");
    if (!rpmb_has_key()) stop("RPMB does not answer as expected");

    int ion = open("/dev/ion", O_RDONLY | O_CLOEXEC);
    struct ion_allocation_data a = { .len = INFO_LEN, .align = 4096, .heap_id_mask = 1u << ION_QSECOM_HEAP_ID };
    if (ion < 0 || ioctl(ion, ION_IOC_ALLOC, &a)) stop("ion: %s", strerror(errno));
    struct ion_fd_data s = { .handle = a.handle };
    if (ioctl(ion, ION_IOC_SHARE, &s)) stop("ion: %s", strerror(errno));
    void *m = mmap(NULL, INFO_LEN, PROT_READ | PROT_WRITE, MAP_SHARED, s.fd, 0);
    if (m == MAP_FAILED) stop("mmap: %s", strerror(errno));
    shared = m;
    shared_fd = s.fd;
}

/* One command in a session of its own, so a read never sees what a write left behind */
static int app_command(uint32_t cmd, uint8_t info[INFO_LEN]) {
    struct QSEECom_handle *h = NULL;
    app_prepare();
    if (q_start(&h, workdir, "keymaster", 1024)) { printf("the keymaster app does not start\n"); return -1; }
    uint32_t *req = (uint32_t *)h->ion_sbuffer, *rsp = (uint32_t *)(h->ion_sbuffer + 64);
    struct QSEECom_ion_fd_info fi;
    memset(&fi, 0, sizeof(fi));
    memset(h->ion_sbuffer, 0, 128);
    if (cmd == CMD_WRITE) memcpy(shared, info, INFO_LEN);
    else memset(shared, 0xa5, INFO_LEN);
    req[0] = cmd;
    req[2] = INFO_LEN;
    rsp[2] = 0x7fffffff;
    fi.data[0].fd = shared_fd;
    fi.data[0].cmd_buf_offset = 4; /* the driver puts the physical address there */
    q_bw(h, 1);
    int r = q_cmd(h, req, 64, rsp, 64, &fi), status = (int)rsp[2];
    q_bw(h, 0);
    q_stop(&h);
    if (r || status) { printf("command 0x%x failed: %d, app status %d\n", cmd, r, status); return -1; }
    if (cmd == CMD_READ) memcpy(info, shared, INFO_LEN);
    return 0;
}
#endif

/* ---- disk ---- */
static void disk_read(uint64_t off, uint8_t *b, size_t n) {
    if (pread64(disk, b, n, (off64_t)off) != (ssize_t)n) stop("reading the storage: %s", strerror(errno));
}
/* One request, then a comparison with what the storage returns. 0 when it is really there. */
static int disk_write(uint64_t off, const uint8_t *b, size_t n) {
    static uint8_t back[GPT_LEN] __attribute__((aligned(4096)));
    wrote = 1;
    if (disk_pwrite(b, n, (off64_t)off) != (ssize_t)n) printf("write: %s\n", strerror(errno));
    fsync(disk);
    disk_read(off, back, n);
    return memcmp(back, b, n) ? -1 : 0;
}

/* ---- partition table ---- */
static uint32_t crc32(const uint8_t *p, size_t n) {
    uint32_t c = ~0u;
    while (n--) {
        c ^= *p++;
        for (int i = 0; i < 8; i++) c = (c >> 1) ^ (0xedb88320u & -(c & 1));
    }
    return ~c;
}
static uint32_t header_crc(const uint8_t *h) {
    uint8_t t[512];
    memcpy(t, h, 512);
    p32(t + 16, 0);
    return crc32(t, g32(h + 12));
}
static int gpt_valid(const uint8_t *d) {
    const uint8_t *h = d + 512;
    if (memcmp(h, "EFI PART", 8) || g32(h + 12) < 92 || g32(h + 12) > 512) return 0;
    if (g64(h + 24) != 1 || g64(h + 72) != 2 || g32(h + 84) != 128) return 0;
    if (g32(h + 80) == 0 || g32(h + 80) > 128) return 0;
    return header_crc(h) == g32(h + 16) && crc32(d + 1024, g32(h + 80) * 128) == g32(h + 88);
}
static void utf16(const char *s, uint8_t out[72]) {
    memset(out, 0, 72);
    for (int i = 0; s[i] && i < 35; i++) out[2 * i] = (uint8_t)s[i];
}
/* index, -1 when it does not exist, -2 when it exists more than once */
static int gpt_find(const uint8_t *d, const char *name) {
    uint8_t n[72];
    int at = -1;
    utf16(name, n);
    for (uint32_t i = 0; i < g32(d + 512 + 80); i++) {
        if (memcmp(d + 1024 + 128 * i + 56, n, 72)) continue;
        if (at >= 0) return -2;
        at = (int)i;
    }
    return at;
}
static void gpt_load(void) {
    disk_read(0, gpt, GPT_LEN);
    if (!gpt_valid(gpt)) stop("the partition table is not valid");
}
static uint64_t part_offset(const char *name, uint64_t *len) {
    int i = gpt_find(gpt, name);
    if (i < 0) stop("no partition '%s'", name);
    uint64_t a = g64(gpt + 1024 + 128 * i + 32), b = g64(gpt + 1024 + 128 * i + 40);
    if (a < 34 || b < a) stop("partition '%s' has no valid place", name);
    if (len) *len = (b - a + 1) * 512;
    return a * 512;
}
static size_t part_read(const char *name) {
    uint64_t len, off = part_offset(name, &len);
    if (len > sizeof(image)) stop("partition '%s' is too large", name);
    disk_read(off, image, len);
    return len;
}
/* The phone has no backup table, so header and entry go out in one request */
static void gpt_rename(const char *from, const char *to) {
    gpt_load();
    int e = gpt_find(gpt, from);
    if (e < 0 || gpt_find(gpt, to) != -1) stop("the partition names are not as expected");
    memcpy(io, gpt, GPT_LEN);
    utf16(to, io + 1024 + 128 * e + 56);
    p32(io + 512 + 88, crc32(io + 1024, g32(io + 512 + 80) * 128));
    p32(io + 512 + 16, header_crc(io + 512));
    size_t n = (1024 + 128 * (size_t)(e + 1) + 4095) & ~(size_t)4095;
    if (!gpt_valid(io) || gpt_find(io, to) != e || memcmp(io + n, gpt + n, GPT_LEN - n)) stop("internal error");
    if (disk_write(0, io, n)) {
        printf("the partition table did not arrive, putting the old one back: %s\n",
               disk_write(0, gpt, n) ? "FAILED, do not restart" : "ok");
        stop("the partition was not renamed");
    }
    gpt_load();
    printf("partition name: %s -> %s, verified\n", from, to);
}

/* ---- the bootloader's device info, same layout in RPMB and in devinfo ---- */
static int info_ok(const uint8_t *b) {
    return !memcmp(b, MAGIC, sizeof(MAGIC)) && g32(b + OFF_UNLOCKED) <= 1 && g32(b + OFF_CRITICAL) <= 1;
}
static int unlocked(const uint8_t *b) { return g32(b + OFF_UNLOCKED) == 1; }
static void set_lock(uint8_t *b, uint32_t v) { p32(b + OFF_UNLOCKED, v); p32(b + OFF_CRITICAL, v); }

static void devinfo_read(uint8_t b[INFO_LEN]) {
    disk_read(part_offset("devinfo", NULL), io, INFO_LEN);
    memcpy(b, io, INFO_LEN);
    if (!info_ok(b)) stop("unexpected contents of devinfo");
}
static void rpmb_read(uint8_t b[INFO_LEN]) {
    if (app_command(CMD_READ, b)) stop("the state in RPMB could not be read");
    if (!info_ok(b)) stop("unexpected contents in RPMB");
}
static void rpmb_set(uint32_t v) {
    uint8_t want[INFO_LEN], got[INFO_LEN];
    rpmb_read(want);
    set_lock(want, v);
    wrote = 1;
    int r = app_command(CMD_WRITE, want);
    rpmb_read(got);
    if (r || memcmp(got, want, INFO_LEN)) stop("the state in RPMB is not as wanted, it says %s", unlocked(got) ? "unlocked" : "locked");
    printf("RPMB state: %s, verified\n", v ? "unlocked" : "locked");
}

/* ---- checks before anything is touched ---- */
/* Movw/movt in the bootloader: finds the command which goes with an error text */
static uint32_t movw_imm(uint32_t x) { return ((x >> 4) & 0xf000) | (x & 0xfff); }
static int is_mov(uint32_t x, uint32_t op) { return (x & 0xfff00000) == op; }
static long command_for(const uint8_t *c, uint32_t size, uint32_t base, const char *text) {
    size_t n = strlen(text);
    long hit = -1, cmd = -1;
    int uses = 0;
    for (size_t i = 0; i + n < size; i++) {
        if (memcmp(c + i, text, n)) continue;
        if (hit >= 0) return -1;
        hit = (long)i;
    }
    if (hit < 0) return -1;
    uint32_t addr = base + (uint32_t)hit;
    for (uint32_t i = 0; i + 16 < size; i += 4) {
        uint32_t x = g32(c + i);
        int ok = 0;
        if (!is_mov(x, 0xe3000000) || movw_imm(x) != (addr & 0xffff)) continue;
        for (uint32_t k = 4; k <= 12; k += 4) {
            uint32_t y = g32(c + i + k);
            if (is_mov(y, 0xe3400000) && ((x ^ y) & 0xf000) == 0 && movw_imm(y) == addr >> 16) ok = 1;
        }
        if (!ok) continue;
        if (++uses > 1) return -1;
        uint32_t s = i;
        while (s && i - s < 0x200 && (g32(c + s) & 0xffff4000) != 0xe92d4000) s -= 4; /* push {..., lr} */
        if ((g32(c + s) & 0xffff4000) != 0xe92d4000) return -1;
        for (uint32_t k = s; k < i; k += 4) {
            uint32_t y = g32(c + k), z = g32(c + k + 4);
            if (!is_mov(y, 0xe3000000) || (movw_imm(y) & 0xff00) != 0x200) continue;
            if (is_mov(z, 0xe3400000) && ((y ^ z) & 0xf000) == 0) continue; /* an address */
            if (cmd >= 0) return -1;
            cmd = movw_imm(y);
        }
    }
    return cmd;
}
static void check_bootloader(void) {
    size_t len = part_read("aboot");
    uint32_t off = 0, base = 0, size = 0, ph = g32(image + 28);
    int n = image[44];
    if (memcmp(image, "\177ELF\001", 5)) stop("unknown bootloader format");
    for (int i = 0; i < n && ph + 32u * (i + 1) <= len; i++) {
        const uint8_t *p = image + ph + 32 * i;
        if (g32(p) == 1 && g32(p + 16) > size && (uint64_t)g32(p + 4) + g32(p + 16) <= len) {
            off = g32(p + 4);
            base = g32(p + 8);
            size = g32(p + 16) & ~3u;
        }
    }
    long r = size ? command_for(image + off, size, base, "Reading device info failed: Error: %d") : -1;
    long w = size ? command_for(image + off, size, base, "Writing device info failed: Error: %d") : -1;
    if (r != CMD_READ || w != CMD_WRITE) stop("this bootloader does not use the known commands (0x%lx 0x%lx)", r, w);
    printf("bootloader: known commands\n");
}

static int put(const char *dir, const char *name, const char *mode, const void *b, size_t n) {
    char path[400];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *f = fopen(path, mode);
    if (!f) return -1;
    int bad = fwrite(b, 1, n, f) != n || fflush(f) || fsync(fileno(f));
    return fclose(f) || bad ? -1 : 0;
}
/* The signed app in the form the driver loads: .mdt and .bNN */
static void app_split(const char *partition) {
    size_t len = part_read(partition);
    uint32_t ph = g32(image + 28);
    int n = image[44];
    char name[32];
    if (memcmp(image, "\177ELF\001", 5) || n < 3 || n > 20 || ph + 32u * n > len) stop("the keymaster app is damaged");
    for (int i = 0; i < n; i++) {
        uint32_t off = g32(image + ph + 32 * i + 4), size = g32(image + ph + 32 * i + 16);
        if ((uint64_t)off + size > len) stop("the keymaster app is damaged");
        snprintf(name, sizeof(name), "keymaster.b%02d", i);
        if (put(workdir, name, "wb", image + off, size)) stop("cannot write to %s", workdir);
        if (i < 2 && put(workdir, "keymaster.mdt", i ? "ab" : "wb", image + off, size)) stop("cannot write to %s", workdir);
    }
}
static void cleanup(void) {
    char path[300];
    if (!workdir[0]) return;
    for (int i = -1; i < 20; i++) {
        if (i < 0) snprintf(path, sizeof(path), "%s/keymaster.mdt", workdir);
        else snprintf(path, sizeof(path), "%s/keymaster.b%02d", workdir, i);
        unlink(path);
    }
    rmdir(workdir);
    workdir[0] = 0;
}

/* ---- the two ways ---- */
struct state { int real_name, booted_real, orange, devinfo, rpmb; }; /* rpmb: -1 = not readable now */
static uint8_t devinfo[INFO_LEN], rpmb[INFO_LEN];
static char dir[200];

static int next_boot_ok(const struct state *s) { return s->real_name ? s->rpmb == 1 : s->devinfo; }
static void must_boot(const struct state *s) {
    if (!next_boot_ok(s)) stop("internal check: the phone would not start after this step");
}
static struct state look(int with_app) {
    struct state s;
    static char c[4096];
    int r, f;
    gpt_load();
    r = gpt_find(gpt, REAL_NAME);
    f = gpt_find(gpt, FAKE_NAME);
    if ((r < 0) == (f < 0) || r == -2 || f == -2) stop("the partition names are not as expected");
    s.real_name = r >= 0;
    cmdline(c, sizeof(c));
    s.booted_real = !!strstr(c, "androidboot.keymaster=1");
    s.orange = !!strstr(c, "androidboot.verifiedbootstate=orange");
    devinfo_read(devinfo);
    s.devinfo = unlocked(devinfo);
    /* A real boot closes the state. It was unlocked then, or the phone would not run this. */
    s.rpmb = s.booted_real && s.orange ? 1 : -1;
    if (with_app && !s.booted_real) {
        app_split(s.real_name ? REAL_NAME : FAKE_NAME);
        rpmb_read(rpmb);
        s.rpmb = unlocked(rpmb);
    }
    return s;
}
static void show(const struct state *s) {
    printf("running with:   %s unlock\n", s->booted_real ? "the REAL" : "the FAKE");
    printf("partition name: %s\n", s->real_name ? REAL_NAME : FAKE_NAME);
    printf("RPMB state:     %s\n", s->rpmb < 0 ? "not readable" : s->rpmb ? "unlocked" : "locked");
    printf("devinfo state:  %s\n", s->devinfo ? "unlocked" : "locked");
    printf("next start:     %s unlock%s\n", s->real_name ? "REAL" : "FAKE", next_boot_ok(s) ? "" : ", BUT THE PHONE WOULD BE LOCKED");
}
static void backup(const struct state *s) {
    char b[260];
    int i;
    for (i = 1; i < 1000; i++) {
        snprintf(b, sizeof(b), "%s/kyt33-backup-%d", dir, i);
        if (!mkdir(b, 0700)) break;
        if (errno != EEXIST) stop("cannot create %s: %s", b, strerror(errno));
    }
    size_t n = part_read(s->real_name ? REAL_NAME : FAKE_NAME);
    if (i == 1000 || put(b, "gpt-first-34-sectors.bin", "wb", gpt, 34 * 512) || put(b, "devinfo-4k.bin", "wb", devinfo, INFO_LEN) ||
        put(b, "keymaster.img", "wb", image, n) || (!s->booted_real && put(b, "rpmb-state.bin", "wb", rpmb, INFO_LEN)))
        stop("the backup failed");
    printf("backup:         %s (copy it to a PC)\n", b);
}

static int do_unlock(struct state s) {
    if (s.rpmb != 1) {
        rpmb_set(1);
        s.rpmb = 1;
    }
    if (!s.real_name) {
        s.real_name = 1;
        must_boot(&s);
        gpt_rename(FAKE_NAME, REAL_NAME);
    }
    printf("DONE. Restart the phone. Then ro.boot.verifiedbootstate must say orange.\n");
    return EXIT_DONE;
}

static int do_relock(struct state s) {
    if (!s.devinfo) {
        /* The fake unlock needs it. The bootloader write-protects devinfo while Android runs. */
        uint8_t *b = io;
        memcpy(b, devinfo, INFO_LEN);
        set_lock(b, 1);
        uint8_t old[INFO_LEN];
        memcpy(old, devinfo, INFO_LEN);
        int bad = disk_write(part_offset("devinfo", NULL), b, INFO_LEN);
        devinfo_read(devinfo);
        if (bad) {
            wrote = !!memcmp(old, devinfo, INFO_LEN);
            stop("devinfo says locked and is write-protected now. Run this once in recovery first");
        }
        s.devinfo = unlocked(devinfo);
        printf("devinfo state: unlocked, verified\n");
    }
    if (s.real_name) {
        s.real_name = 0;
        must_boot(&s);
        gpt_rename(REAL_NAME, FAKE_NAME);
    }
    if (s.booted_real) {
        printf("HALF DONE. Restart Android and run --relock again, it then locks the RPMB state.\n");
        return EXIT_REBOOT;
    }
    if (s.rpmb) {
        s.rpmb = 0;
        must_boot(&s);
        rpmb_set(0);
    }
    printf("DONE. The phone is back at the fake unlock.\nNever rename the partition by hand now, the phone would be locked.\n");
    return EXIT_DONE;
}

int main(int argc, char **argv) {
    int un = argc == 2 && !strcmp(argv[1], "--unlock"), re = argc == 2 && !strcmp(argv[1], "--relock");
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc > 2 || (argc == 2 && !un && !re && strcmp(argv[1], "--status"))) {
        printf("usage: kyt33-real-unlock [--status | --unlock | --relock]\n"
               "  --status  show the state, change nothing (default)\n"
               "  --unlock  fake unlock -> real unlock\n"
               "  --relock  real unlock -> back to the fake unlock\n");
        return EXIT_USAGE;
    }
    /* A lost adb connection must not stop it half way */
    signal(SIGHUP, SIG_IGN);
    signal(SIGINT, SIG_IGN);
    signal(SIGTERM, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);

    if (geteuid()) stop("run this as root");
    if (!is_kyt33()) stop("this is not a KYT33");
    disk = open(disk_path(), (un || re ? O_RDWR | O_DSYNC : O_RDONLY) | O_DIRECT | O_CLOEXEC);
    if (disk < 0) stop("%s: %s", disk_path(), strerror(errno));

    ssize_t n = readlink("/proc/self/exe", dir, sizeof(dir) - 1);
    dir[n > 0 ? n : 0] = 0;
    char *slash = strrchr(dir, '/');
    if (!slash) stop("cannot find my own directory");
    *slash = 0;
    snprintf(workdir, sizeof(workdir), "%s/kyt33-work-XXXXXX", dir);
    if (!mkdtemp(workdir)) { workdir[0] = 0; stop("cannot write to %s", dir); }

    gpt_load();
    check_bootloader();
    struct state s = look(1);
    show(&s);
    int rc = EXIT_DONE;
    if (un && s.booted_real && s.orange && s.real_name) {
        printf("Nothing to do: the real unlock is active.\n");
    } else if (un || re) {
        int b = battery();
        if (b >= 0 && b < 30) stop("charge the battery first (%d %%)", b);
        if (s.booted_real && !s.orange) stop("the bootloader does not report an unlock");
        backup(&s);
        rc = un ? do_unlock(s) : do_relock(s);
    }
    cleanup();
    return rc;
}
