/* hengevm for Android: boots the virtual Mac from a shell (adb shell), as the
   Mac's command-line tool (host/main.c) does there. The machine itself is
   host/vm.c, shared with the Mac and iOS; the guest's UART (pl011) prints to stdout.

   hengevm --rom AVPBooter.vmapple2.bin --disk disk.img --aux auxiliary.bin --ecid N [--install IPSW] ...
   hengevm --check-cpu
   hengevm --make-machine DIR [--disk-gb N]    (a blank disk.img and auxiliary.bin, as the iOS app makes them)
   hengevm --fetch-rom FILE                     (AVPBooter.vmapple2.bin from Apple, see android/host/rom.c)
   hengevm --unpack-rom BLOCK FILE              (the same from the block fetched elsewhere)
   hengevm --download URL FILE                  (e.g. the restore image; resumes where FILE ends) */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "android_host.h"
#include "dispatch.h"
#include "exception.h"
#include "mmu.h"
#include "pvg_lite.h"
#include "download.h"
#include "rom.h"
#include "vm.h"
#ifdef HENGE_RESTORE
#include "install.h"
#endif

#define m (*hv_vm_machine())
#define cpu (*hv_vm_cpu(0))

static volatile sig_atomic_t interrupted;
static char **saved_argv;      /* for a reset: the program runs again with them */
static struct timespec run_start; /* a reset after a minute's run is no loop: the count starts over */
static const char *boot_display_path;

static void on_signal(int sig) {
    (void)sig;
    interrupted = 1;
    hv_vm_stop();
}

typedef struct RunArgs {
    uint64_t brk, brk_hits, dump_pa, dump_len;
    const char *dump_path;
} RunArgs;
static RunArgs run_args;

static void dump_boot_display(void) {
    if (!boot_display_path) return;
    HvBootDisplay bd;
    if (hv_vm_boot_display(&bd) != 0) {
        fprintf(stderr, "hengevm: no boot display found\n");
        return;
    }
    /* A PPM a phone or PC can open, BGRA turned to RGB. */
    FILE *f = fopen(boot_display_path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%u %u\n255\n", bd.width, bd.height);
    uint8_t *row = malloc((size_t)bd.width * 3);
    for (uint32_t y = 0; row && y < bd.height; y++) {
        const uint8_t *p = bd.pixels + (size_t)y * bd.stride;
        for (uint32_t x = 0; x < bd.width; x++) row[3 * x] = p[4 * x + 2], row[3 * x + 1] = p[4 * x + 1], row[3 * x + 2] = p[4 * x];
        fwrite(row, 1, (size_t)bd.width * 3, f);
    }
    free(row);
    fclose(f);
    fprintf(stderr, "hengevm: boot display %ux%u written to %s\n", bd.width, bd.height, boot_display_path);
}

/* HV_RAM_GREP=word,word: text lines in guest RAM with any of these words, the kernel's log buffer
   among them (as host/main.c does on the Mac), to HV_RAM_GREP_OUT or stderr. */
static void ram_grep(void) {
    if (!getenv("HV_RAM_GREP")) return;
    HvVmapple *bd = hv_vm_board();
    char words[512];
    snprintf(words, sizeof words, "%s", getenv("HV_RAM_GREP"));
    const char *w[16];
    int nw = 0;
    char *save = NULL;
    for (char *t = strtok_r(words, ",", &save); t && nw < 16; t = strtok_r(NULL, ",", &save)) w[nw++] = t;
    FILE *out = getenv("HV_RAM_GREP_OUT") ? fopen(getenv("HV_RAM_GREP_OUT"), "w") : stderr;
    uint64_t hits = 0;
    for (uint64_t i = 0; out && i < bd->ram_size && hits < 20000;) {
        uint64_t j = i;
        while (j < bd->ram_size && j - i < 1024 && bd->ram[j] >= 32 && bd->ram[j] < 127) j++;
        if (j - i >= 12)
            for (int k = 0; k < nw; k++)
                if (memmem(bd->ram + i, j - i, w[k], strlen(w[k]))) {
                    fprintf(out, "%llx: %.*s\n", (unsigned long long)(VMAPPLE_MEM + i), (int)(j - i), bd->ram + i);
                    hits++;
                    break;
                }
        i = j + 1;
    }
    if (out && out != stderr) fclose(out);
    fprintf(stderr, "hengevm: RAM grep: %llu lines\n", (unsigned long long)hits);
}

/* While the machine runs, `touch DISK.dump` asks for the boot display, the kernel's command line and
   HV_RAM_GREP. (Not a signal: the installer's usbmuxd waits in ppoll with every signal unblocked, so
   a signal sent to the process lands on its thread.) */
static char dump_trigger[1100];
static void *display_thread(void *unused) {
    (void)unused;
    for (;;) {
        sleep(1);
        if (!dump_trigger[0] || access(dump_trigger, F_OK) != 0) continue;
        unlink(dump_trigger);
        dump_boot_display();
        hv_android_print_boot_args(stderr);
        ram_grep();
    }
    return NULL;
}

static void *cpu_thread(void *unused) {
    (void)unused;
    RunArgs *a = &run_args;
    hv_vm_cpu_qos();
    m.stop_pc = a->brk;
    int r;
    for (;;) {
        r = hv_vm_run_cpu0();
        if (r != HV_EXIT_HALT || cpu.halted || cpu.pc != a->brk || --a->brk_hits == 0) break;
        m.stop_pc = ~0ull;
        uint64_t at = cpu.pc;
        while (cpu.pc == at && !cpu.halted) {
            m.stop_pc = ~0ull;
            hv_run_one(&cpu);
        }
        m.stop_pc = a->brk;
    }
    fprintf(stderr, "\nhengevm: stopped (%s) after %llu blocks, %d translated\n",
            interrupted ? "interrupted" : hv_vm_reason_name(r), (unsigned long long)cpu.icount, m.nblocks);
    hv_android_report_cpu0(stderr);
    if (a->dump_path) {
        FILE *f = fopen(a->dump_path, "wb");
        void *p = hv_phys_ptr(&m, a->dump_pa, a->dump_len);
        if (f && p) fwrite(p, 1, a->dump_len, f);
        if (f) fclose(f);
        fprintf(stderr, "hengevm: %s %llu bytes at %llx to %s\n", p ? "wrote" : "cannot dump", (unsigned long long)a->dump_len,
                (unsigned long long)a->dump_pa, a->dump_path);
    }
    dump_boot_display();
    hv_android_print_boot_args(stderr);
    ram_grep();
    hv_vm_flush_disks();
    fflush(stdout);
    /* The guest asked for a reset (PSCI SYSTEM_RESET: iBoot does to apply what it staged, macOS to
       restart): a machine started afresh, as a Mac's reset is (RAM cleared, disks and NVRAM kept),
       by running this program again with its arguments. HV_RESETS counts them; after 5 in a row
       without the guest getting further, it stops. */
    if (!interrupted && cpu.halted == 2) {
        const char *n = getenv("HV_RESETS");
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        int resets = n && now.tv_sec - run_start.tv_sec < 60 ? atoi(n) : 0;
        if (resets < 5) {
            char next[16];
            snprintf(next, sizeof next, "%d", resets + 1);
            setenv("HV_RESETS", next, 1);
            fprintf(stderr, "hengevm: the guest reset the machine: starting it again (%d)\n", resets + 1);
            execv("/proc/self/exe", saved_argv);
            fprintf(stderr, "hengevm: cannot start again: %s\n", strerror(errno));
        } else {
            fprintf(stderr, "hengevm: the guest reset the machine %d times in a row: stopping\n", resets);
        }
    }
    exit(0);
    return NULL;
}

/* --make-machine DIR: machine.c's new machine, its ECID printed. */
static int make_machine(const char *dir, uint64_t disk_gb) {
    char err[512];
    uint64_t ecid;
    if (hv_android_make_machine(dir, disk_gb, &ecid, err, sizeof err) != 0) {
        fprintf(stderr, "hengevm: %s\n", err);
        return 1;
    }
    printf("%llu\n", (unsigned long long)ecid);
    return 0;
}

#ifdef HENGE_RESTORE
static void install_progress(int step, double p, void *user) {
    (void)user;
    static int last_step = -1, last_pct = -1;
    int pct = (int)(p * 100);
    if (step == last_step && pct / 5 == last_pct / 5) return;
    last_step = step, last_pct = pct;
    if (step == HV_INSTALL_DONE) fprintf(stderr, "hengevm: install: done\n");
    else if (step == HV_INSTALL_FAILED) fprintf(stderr, "hengevm: install: failed\n");
    else fprintf(stderr, "hengevm: install: step %d %d%%\n", step, pct);
    if ((step == HV_INSTALL_DONE || step == HV_INSTALL_FAILED) && getenv("HV_INSTALL_STOP_AT_END")) {
        sleep(3);
        hv_vm_stop();
    }
}
#endif

/* HV_POWER_AT=SECS[,SECS...] (testing): press the power button (GPIO pin 6, held 200 ms) that many
   seconds after the start; HV_POWER_KEY=1 also taps Ctrl+Power on the USB keyboard then. */
static void *power_presses(void *arg) {
    (void)arg;
    const char *at = getenv("HV_POWER_AT");
    int key = getenv("HV_POWER_KEY") != NULL;
    double done = 0;
    while (at && *at) {
        char *end;
        double t = strtod(at, &end);
        if (end == at) break;
        if (t > done) usleep((useconds_t)((t - done) * 1e6));
        done = t;
        HvVmapple *b = hv_vm_board();
        fprintf(stderr, "hengevm: power button at %.0f s%s" "\n", t, key ? " (and Ctrl+Power)" : "");
        if (b && b->gpio) {
            hv_pl061_set_input(b->gpio, HV_PL061_POWER_PIN, 1);
            usleep(200000);
            hv_pl061_set_input(b->gpio, HV_PL061_POWER_PIN, 0);
        }
        if (key && b && b->usb) {
            hv_xhci_key_linux(b->usb, 29, 1);
            hv_xhci_key_linux(b->usb, 116, 1);
            usleep(100000);
            hv_xhci_key_linux(b->usb, 116, 0);
            hv_xhci_key_linux(b->usb, 29, 0);
        }
        at = *end == ',' ? end + 1 : end;
    }
    return NULL;
}

static void usage(void) {
    fprintf(stderr,
            "usage: hengevm --rom FILE --disk FILE --aux FILE --ecid N [--seed N] [--ram MB] [--cpus N] [--log N] [--trace 1]\n"
            "               [--stats SECONDS] [--no-chain] [--break PC [--break-hits N]] [--dump PA LEN FILE]\n"
            "               [--aux-offset BYTES] [--boot-display FILE.ppm] [--install IPSW]\n"
            "       hengevm --check-cpu\n"
            "       hengevm --make-machine DIR [--disk-gb N]\n"
            "       hengevm --fetch-rom FILE | --unpack-rom BLOCK FILE | --download URL FILE\n");
    exit(2);
}

int main(int argc, char **argv) {
    saved_argv = argv;
    clock_gettime(CLOCK_MONOTONIC, &run_start);
    const char *rom = NULL, *disk_path = NULL, *aux_path = NULL, *install_ipsw = NULL, *make_dir = NULL;
    uint64_t seed = 0, ecid = 0, ram_mb = 2048, aux_offset = 16384, disk_gb = 64;
    int log = 1, trace = 0, no_chain = 0, stats = 0, ncpus = 2;
    uint64_t watch = 0, watch_pa = 0, brk = ~0ull, brk_hits = 1, dump_pa = 0, dump_len = 0;
    const char *dump_path = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--check-cpu")) {
            printf("CPU features the guest is told about (core/sysreg.c), on this CPU:\n");
            int missing = hv_android_check_cpu(stdout);
            printf("%s\n", missing ? "Some are missing: the guest could run instructions this CPU lacks." : "All present.");
            return missing ? 1 : 0;
        }
        if (!strcmp(argv[i], "--fetch-rom") && i + 1 < argc) {
            int r = hv_rom_fetch(argv[i + 1]);
            fprintf(stderr, "hengevm: boot ROM %s\n", r == 0 ? "fetched and checked" : "not fetched");
            return r == 0 ? 0 : 1;
        }
        if (!strcmp(argv[i], "--lzfse-decode") && i + 2 < argc) return hv_lzfse_decode_file(argv[i + 1], argv[i + 2]) == 0 ? 0 : 1;
        if (!strcmp(argv[i], "--download") && i + 2 < argc) return hv_download(argv[i + 1], argv[i + 2]) == 0 ? 0 : 1;
        if (!strcmp(argv[i], "--unpack-rom") && i + 2 < argc) {
            int r = hv_rom_unpack_file(argv[i + 1], argv[i + 2]);
            fprintf(stderr, "hengevm: boot ROM %s\n", r == 0 ? "unpacked and checked" : "not unpacked");
            return r == 0 ? 0 : 1;
        }
        if (!strcmp(argv[i], "--no-chain")) {
            no_chain = 1;
            continue;
        }
        if (i + 1 >= argc) usage();
        if (!strcmp(argv[i], "--rom")) rom = argv[++i];
        else if (!strcmp(argv[i], "--disk")) disk_path = argv[++i];
        else if (!strcmp(argv[i], "--aux")) aux_path = argv[++i];
        else if (!strcmp(argv[i], "--ecid")) ecid = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--seed")) seed = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--ram")) ram_mb = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--cpus")) ncpus = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--log")) log = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--trace")) trace = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--stats")) stats = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--watch")) watch = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--watch-pa")) watch_pa = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--break")) brk = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--break-hits")) brk_hits = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--dump") && i + 3 < argc) {
            dump_pa = strtoull(argv[++i], NULL, 0);
            dump_len = strtoull(argv[++i], NULL, 0);
            dump_path = argv[++i];
        }
        else if (!strcmp(argv[i], "--aux-offset")) aux_offset = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--boot-display")) boot_display_path = argv[++i];
        else if (!strcmp(argv[i], "--install")) install_ipsw = argv[++i];
        else if (!strcmp(argv[i], "--make-machine")) make_dir = argv[++i];
        else if (!strcmp(argv[i], "--disk-gb")) disk_gb = strtoull(argv[++i], NULL, 0);
        else usage();
    }
    if (make_dir) return make_machine(make_dir, disk_gb);
    if (!rom || !disk_path || !aux_path) usage();
#ifndef HENGE_RESTORE
    if (install_ipsw) {
        fprintf(stderr, "hengevm: this build has no installer (built without the restore stack)\n");
        return 2;
    }
#endif
    setvbuf(stderr, NULL, _IONBF, 0);
    /* The restore tools put scratch files in $TMPDIR, else /tmp, which Android has not. */
    if (!getenv("TMPDIR")) setenv("TMPDIR", "/data/local/tmp", 0);
    if (hv_android_check_cpu(NULL)) {
        fprintf(stderr, "hengevm: this CPU lacks features the guest is told about:\n");
        hv_android_check_cpu(stderr);
    }

    snprintf(dump_trigger, sizeof dump_trigger, "%s.dump", disk_path);
    unlink(dump_trigger);

    HvVmConfig vc = {.rom = rom, .disk = disk_path, .aux = aux_path, .aux_offset = aux_offset, .ecid = ecid, .seed = seed,
                     .ram_mb = ram_mb, .ncpus = ncpus, .log = log, .no_net = 1, .no_sound = 1,
                     .installer = install_ipsw != NULL};
    if (getenv("HV_JIT_MB")) vc.jit_bytes = (size_t)atoi(getenv("HV_JIT_MB")) << 20;
    char err[256];
    if (hv_vm_create(&vc, err, sizeof err) != 0) {
        fprintf(stderr, "hengevm: %s\n", err);
        return 1;
    }
    fprintf(stderr, "hengevm: %d CPUs, %llu MB RAM, JIT region %zu MB (%s), counter %llu Hz\n", ncpus,
            (unsigned long long)ram_mb, m.jit.capacity * 4 >> 20, m.jit.rw_diff ? "RX + RW alias" : "RWX",
            (unsigned long long)hv_android_cnt_freq);
    m.trace = trace;
    m.watch_va = watch;
    m.watch_pa = watch_pa;
    if (stats) m.stats_interval = stats;
    m.chain = !no_chain && brk == ~0ull;
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
#ifdef HENGE_RESTORE
    if (install_ipsw) {
        char work[1024];
        snprintf(work, sizeof work, "%s.restore", disk_path);
        mkdir(work, 0755);
        if (hv_install_start(hv_vm_board()->vusb, install_ipsw, work, ecid, install_progress, NULL) != 0) {
            fprintf(stderr, "hengevm: cannot start the installer\n");
            return 1;
        }
        usleep(500000); /* usbmuxd installs its own handlers; take SIGINT and SIGTERM back */
        signal(SIGINT, on_signal);
        signal(SIGTERM, on_signal);
    }
#endif
    run_args = (RunArgs){brk, brk_hits, dump_pa, dump_len, dump_path};
    hv_vm_start(0, NULL);
    if (getenv("HV_POWER_AT")) {
        pthread_t pt;
        if (pthread_create(&pt, NULL, power_presses, NULL) == 0) pthread_detach(pt);
    }
    pthread_t t;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 8u << 20);
    pthread_create(&t, &attr, cpu_thread, NULL);
    pthread_t d;
    pthread_create(&d, NULL, display_thread, NULL);
    hv_android_add_boot_args(getenv("HV_KERNEL_BOOT_ARGS"));
    pthread_join(t, NULL);
    return 0;
}
