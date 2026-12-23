/* The Hayate app's way into Henge's engine (libhayate.so): dev.hayate.android.Native's calls, as
   crates/hayate-android implemented them for Hayate's own engine, on Henge's CPU core and devices
   with Hayate's GPU replayer (hayate-pvg, linked in as the pvg-vk library). One Mac per process. */
#include "adpf.h"
#include "balloon_auto.h"
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <android/log.h>
#include <android/native_window_jni.h>

#include "android_host.h"
#include "audio_mac.h"
#include "emulate.h"
#include "install.h"
#include "pl061.h"
#include "pvg_lite.h"
#include "rom.h"
#include "state.h"
#include "vm.h"
#include "vmapple.h"
#include "xhci.h"

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "hayate", __VA_ARGS__)

enum { NOT_STARTED, RUNNING, STOPPED, RESET, SHUT_DOWN, RESUMING, SUSPENDING, SUSPENDED };
static volatile int state;
static struct timespec started_at;
static char files_dir[1024];

static ANativeWindow *window;
static pthread_mutex_t window_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t screen_w = 1920, screen_h = 1080;
static volatile uint64_t boot_frames;

/* ---- the serial console: the guest's UART writes to stdout, a pipe read here ---- */

#define CONSOLE_LINES 200
static pthread_mutex_t console_lock = PTHREAD_MUTEX_INITIALIZER;
static char *console[CONSOLE_LINES];
static unsigned console_next, console_count;
static char partial[512];
static size_t partial_len;

static void console_byte(char c) {
    if (c == '\n') {
        partial[partial_len] = 0;
        free(console[console_next]);
        console[console_next] = strdup(partial);
        console_next = (console_next + 1) % CONSOLE_LINES;
        if (console_count < CONSOLE_LINES) console_count++;
        partial_len = 0;
    } else if (c != '\r' && partial_len < sizeof partial - 1) {
        partial[partial_len++] = (unsigned char)c >= 0x80 || (unsigned char)c < 0x20 ? '?' : c; /* NewStringUTF takes no stray bytes */
    }
}

static void *serial_thread(void *arg) {
    int fd = (int)(intptr_t)arg;
    char path[1100];
    snprintf(path, sizeof path, "%s/hayate-serial.log", files_dir);
    int out = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    char buf[4096];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        if (out >= 0) (void)!write(out, buf, (size_t)n);
        pthread_mutex_lock(&console_lock);
        for (ssize_t i = 0; i < n; i++) console_byte(buf[i]);
        pthread_mutex_unlock(&console_lock);
    }
    return NULL;
}

/* Early iBoot/kernel framebuffer is pulled directly into an Android ImageView from Java (`bootFrame`)
   so `ANativeWindow` stays untouched by CPU locks until Vulkan swapchain attaches cleanly. */

/* ---- start ---- */

static double seconds_since_start(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)(now.tv_sec - started_at.tv_sec) + (now.tv_nsec - started_at.tv_nsec) / 1e9;
}

/* Why the machine stopped, in a few words, for the app to show (stopReason). */
static char stop_reason[160];

static void on_machine_exit(int reason) {
    HvCpu *c = hv_vm_cpu(0);
    snprintf(stop_reason, sizeof stop_reason, "%s, guest PC %llx at EL%u, after %.0f s", c->halted == 4 ? "the guest panicked" : hv_vm_reason_name(reason),
             (unsigned long long)c->pc, c->el, seconds_since_start());
    fprintf(stderr, "\nhayate: the machine stopped (%s) after %.1f s, halted %u\n", hv_vm_reason_name(reason), seconds_since_start(), c->halted);
    hv_android_report_cpu0(stderr);
    hv_emul_report(stderr);
    hv_vm_flush_disks();
    /* PSCI SYSTEM_OFF (1) or SYSTEM_RESET (2), else stopped (3 by the host, 4 the guest's panic, or an error) */
    state = c->halted == 1 ? SHUT_DOWN : c->halted == 2 ? RESET : STOPPED;
    LOG("the Mac %s", state == SHUT_DOWN ? "shut down" : state == RESET ? "restarts" : "stopped");
}

/* This CPU's features, for a log read on another phone: those it lacks are hidden from the guest
   (core/sysreg.c), and what the guest runs of them anyway is done in C (core/emulate.c). */
static void log_host_cpu(void) {
    uint32_t lack = hv_host_missing();
    fprintf(stderr, "hayate: this CPU's features:\n");
    hv_android_check_cpu(stderr);
    static const char *names[] = {"flagm", "jscvt", "fcma", "frintts", "sha3", "sha512", "fhm", "lrcpc", "lrcpc2"};
    if (!lack) return;
    fprintf(stderr, "hayate: done in software (this CPU lacks them):");
    for (int i = 0; i < 9; i++)
        if (lack & 1u << i) fprintf(stderr, " %s", names[i]);
    fprintf(stderr, "\n");
}

static void jstr(JNIEnv *env, jstring s, char *out, size_t n) {
    out[0] = 0;
    if (!s) return;
    const char *c = (*env)->GetStringUTFChars(env, s, NULL);
    snprintf(out, n, "%s", c);
    (*env)->ReleaseStringUTFChars(env, s, c);
}

static int exists(const char *dir, const char *name) {
    char p[1200];
    snprintf(p, sizeof p, "%s/%s", dir, name);
    return access(p, R_OK) == 0;
}

static void set_default(const char *name, const char *value) {
    if (!getenv(name)) setenv(name, value, 1);
}

/* The Mac suspended by the app's menu: all of it in one file beside its disk, used up by the next start
   (host/state.c). */
static char state_path[1100];
static volatile int resumed; /* HV_RESUME_* */
static char start_args[512];

static void run_machine(void) {
    clock_gettime(CLOCK_MONOTONIC, &started_at);
    char list[1200];
    snprintf(list, sizeof list, "%s", state_path);
    char *name = strrchr(list, '/');
    if (name) {
        snprintf(name, sizeof list - (size_t)(name - list), "/translations");
        hv_vm_code_list(list);
    }
    state = RUNNING;
    hv_vm_start(1, on_machine_exit);
}

static void *resume_thread(void *unused) {
    (void)unused;
    pthread_setname_np(pthread_self(), "hengevm.resume");
    int r = hv_vm_resume(state_path);
    resumed = r;
    if (r == HV_RESUME_BROKEN) {
        snprintf(stop_reason, sizeof stop_reason, "the suspended state could not be put back");
        fprintf(stderr, "hayate: the resume broke off half way, not starting\n");
        state = STOPPED;
        return NULL;
    }
    LOG("the suspended Mac %s", r == HV_RESUME_DONE ? "goes on" : "could not be resumed: starting it as usual");
    run_machine();
    if (r != HV_RESUME_DONE) hv_android_add_boot_args(start_args);
    return NULL;
}

static void *suspend_thread(void *unused) {
    (void)unused;
    pthread_setname_np(pthread_self(), "hengevm.suspend");
    int r = hv_vm_suspend(state_path);
    /* unless the Mac stopped by itself meanwhile */
    if (r != 0) __sync_bool_compare_and_swap(&state, SUSPENDING, RUNNING);
    else if (!__sync_bool_compare_and_swap(&state, SUSPENDING, SUSPENDED)) hv_state_discard(state_path);
    LOG("the Mac %s", r == 0 ? "is suspended" : "could not be suspended and runs on");
    return NULL;
}

/* Saves the running Mac and stops it: state() goes from SUSPENDING to SUSPENDED (end the process then),
   or back to RUNNING when it could not be saved. False: not running. */
JNIEXPORT jboolean JNICALL Java_dev_hayate_android_Native_suspend(JNIEnv *env, jclass cls) {
    (void)env, (void)cls;
    if (!state_path[0] || !__sync_bool_compare_and_swap(&state, RUNNING, SUSPENDING)) return JNI_FALSE;
    pthread_t t;
    if (pthread_create(&t, NULL, suspend_thread, NULL) != 0) {
        state = RUNNING;
        return JNI_FALSE;
    }
    pthread_detach(t);
    return JNI_TRUE;
}

/* 0 the Mac was started as usual, 1 it went on from where it was suspended, 2 it was suspended but
   could not go on and was started as usual, 3 half put back and not started. */
JNIEXPORT jint JNICALL Java_dev_hayate_android_Native_resumed(JNIEnv *env, jclass cls) {
    (void)env, (void)cls;
    return resumed;
}

/* start(machineDir, ramMb, bootArgs, gpuLib, width, height, widthMm, heightMm): 0 started, -1 already
   running, -2 files missing. */
JNIEXPORT jint JNICALL Java_dev_hayate_android_Native_start(JNIEnv *env, jclass cls, jstring jdir, jint ram_mb, jstring jboot_args,
                                                           jstring jgpu_lib, jint width, jint height, jint width_mm, jint height_mm) {
    (void)cls;
    if (state != NOT_STARTED) return -1;
    char dir[1024], boot_args[512], gpu_lib[1024], err[256];
    jstr(env, jdir, dir, sizeof dir), jstr(env, jboot_args, boot_args, sizeof boot_args), jstr(env, jgpu_lib, gpu_lib, sizeof gpu_lib);
    static const char *const need[] = {"AVPBooter.vmapple2.bin", "auxiliary.bin", "disk.img", "machine.json"};
    for (unsigned i = 0; i < sizeof need / sizeof need[0]; i++)
        if (!exists(dir, need[i])) {
            LOG("missing %s/%s", dir, need[i]);
            return -2;
        }
    /* files/machines/<name>: the logs go to files, beside the machines (run-as can read them) */
    snprintf(files_dir, sizeof files_dir, "%s", dir);
    for (int up = 0; up < 2; up++) {
        char *slash = strrchr(files_dir, '/');
        if (slash) *slash = 0;
    }
    char path[1200];
    hv_perfmap_dir = strdup(files_dir);
    snprintf(path, sizeof path, "%s/hayate-err.log", files_dir);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        dup2(fd, 2);
        close(fd);
    }
    setvbuf(stderr, NULL, _IONBF, 0);
    int pipefd[2];
    if (pipe(pipefd) == 0) {
        dup2(pipefd[1], 1);
        close(pipefd[1]);
        pthread_t t;
        if (pthread_create(&t, NULL, serial_thread, (void *)(intptr_t)pipefd[0]) == 0) pthread_detach(t);
    }
    setvbuf(stdout, NULL, _IONBF, 0);

    /* Guest RAM as a memfd, which the GPU replayer maps again; its caches and scratch in the app's folders.
       The app's storage-memory setting passes a path on the device's storage instead (setEnv before
       start): the kernel then writes guest pages out to the file and reads them back, slow but not
       counted as the app's memory. */
    set_default("HV_RAM_FILE", "memfd");
    set_default("HV_RAM_NO_PREFAULT", "1");
    set_default("HV_SWITCH_FLUSH", "3");
    set_default("HV_SYNC_WAIT", "1");
    set_default("HV_RANGE_DROP", "256");
    set_default("HV_BALLOON", "1");
    set_default("HV_BALLOON_AUTO", "1");
    /* Keep the full 1280 MB JIT cache on 10 GB+ devices to minimize segment rotation stutters,
       with 28% keep tier so both EL1 kernel (~95 MB) and hot dyld shared cache stay resident. */
    double phys_bytes = (double)sysconf(_SC_PHYS_PAGES) * (double)sysconf(_SC_PAGESIZE);
    set_default("HV_JIT_MB", phys_bytes >= 10e9 ? "1280" : phys_bytes >= 7e9 ? "768" : "512");
    set_default("HV_KEEP", phys_bytes >= 10e9 ? "28" : "20");
    char p[1200];
    snprintf(p, sizeof p, "%s/../cache/hayate-tmp", files_dir);
    mkdir(p, 0755);
    char *real = realpath(p, NULL);
    setenv("TMPDIR", real ? real : p, 1);
    free(real);
    /* M2V_SHADOW_WHOLE=1 in the env extra: shadowed attachments copied back whole. It was on for a
       flicker whose cause turned out to be a stale transform buffer (hayate-pvg's sync, fixed), and
       the screens are no longer shadowed where their width is a multiple of 64 (Machines.java). */
    /* HV_PVG_FRAME_LOG=1 in the env extra: a frame equal to one shown 2..16 frames before is logged
       (the flicker's count); off by default, a fingerprint of every frame and a log line per repeat */
    set_default("REIMS_VGPU_LAB_LOG_DIR", files_dir);
    snprintf(p, sizeof p, "%s/m2v-cache", files_dir);
    set_default("REIMS_VGPU_LAB_M2V_DISK", p);
    snprintf(p, sizeof p, "%s/pvg-cache", files_dir);
    mkdir(p, 0755);
    set_default("HV_PVG_VK_CACHE", p);
    /* metal2vulkan's llvm-dis and spirv-val: an app runs files only from its native library folder */
    char libdir[1024];
    snprintf(libdir, sizeof libdir, "%s", gpu_lib);
    char *slash = strrchr(libdir, '/');
    if (slash) {
        *slash = 0;
        static const char *const vars[2] = {"METAL2VULKAN_LLVM_DIS", "METAL2VULKAN_SPIRV_VAL"};
        static const char *const own[2] = {"libllvm_dis.so", "libspirv_val.so"};
        for (int i = 0; i < 2; i++) {
            if (getenv(vars[i])) continue;
            if (exists(libdir, own[i])) snprintf(p, sizeof p, "%s/%s", libdir, own[i]);
            else if (exists(libdir, "libm2vtool.so")) snprintf(p, sizeof p, "%s/libm2vtool.so", libdir);
            else continue;
            setenv(vars[i], p, 1);
        }
    }
    /* the display: the one mode macOS is offered (it takes the size it is given at boot) */
    if (width > 0 && height > 0) {
        screen_w = (uint32_t)width, screen_h = (uint32_t)height;
        hv_pvg_lite_set_mode(screen_w, screen_h);
        hv_pvg_lite_set_size_mm(width_mm > 0 ? (uint32_t)width_mm : 0, height_mm > 0 ? (uint32_t)height_mm : 0);
    }
    /* the machine's identity */
    uint64_t ecid = 0;
    snprintf(p, sizeof p, "%s/machine.json", dir);
    FILE *f = fopen(p, "r");
    if (f) {
        char json[4096];
        size_t n = fread(json, 1, sizeof json - 1, f);
        json[n] = 0;
        fclose(f);
        char *e = strstr(json, "\"ecid\"");
        if (e) {
            e += 6;
            while (*e && (*e < '0' || *e > '9')) e++;
            ecid = strtoull(e, NULL, 10);
        }
    }
    long cores = sysconf(_SC_NPROCESSORS_ONLN);
    int cpus = getenv("HAYATE_CPUS") ? atoi(getenv("HAYATE_CPUS")) : cores < 4 ? (int)cores : 4;
    if (cpus < 1) cpus = 1;
    if (cpus > 8) cpus = 8;
    log_host_cpu();
    char rom[1200], disk[1200], aux[1200];
    snprintf(rom, sizeof rom, "%s/AVPBooter.vmapple2.bin", dir);
    snprintf(disk, sizeof disk, "%s/disk.img", dir);
    snprintf(aux, sizeof aux, "%s/auxiliary.bin", dir);
    HvVmConfig vc = {.rom = rom, .disk = disk, .aux = aux, .aux_offset = 16384, .ecid = ecid,
                     .ram_mb = (uint64_t)(ram_mb < 1024 ? 1024 : ram_mb), .ncpus = cpus, .log = 1,
                     .no_net = getenv("HAYATE_NO_NET") != NULL, .no_sound = getenv("HAYATE_NO_SOUND") != NULL};
    if (hv_vm_create(&vc, err, sizeof err) != 0) {
        fprintf(stderr, "hayate: %s\n", err);
        LOG("the engine could not start: %s", err);
        return -2;
    }
    hv_vm_machine()->chain = 1; /* translated blocks branch to each other */
    if (hv_vm_board() && hv_vm_board()->usb) {
        uint16_t tw = width_mm > 0 ? (uint16_t)width_mm : (uint16_t)((uint64_t)screen_w * 254 / 1600);
        uint16_t th = height_mm > 0 ? (uint16_t)height_mm : (uint16_t)((uint64_t)screen_h * 254 / 1600);
        hv_xhci_set_touch_size_mm(hv_vm_board()->usb, tw, th);
    }
    fprintf(stderr, "hayate: Henge engine, %d CPUs, %d MB RAM, display %ux%u (%dx%d mm), ecid %llu, kernel command line + \"%s\"\n",
            cpus, ram_mb, screen_w, screen_h, width_mm, height_mm, (unsigned long long)ecid, boot_args);
    LOG("starting the Mac in %s (Henge engine, %d CPUs, %d MB)", dir, cpus, ram_mb);
    const char *extra = boot_args[0] ? boot_args : getenv("HV_KERNEL_BOOT_ARGS");
    snprintf(state_path, sizeof state_path, "%s/suspended.state", dir);
    if (getenv("HV_STATE_FROM") && getenv("HV_DISK_OVERLAY")) snprintf(state_path, sizeof state_path, "%s", getenv("HV_STATE_FROM")); /* measuring */
    if (access(state_path, F_OK) == 0) { /* seconds of reading: not on the app's main thread */
        snprintf(start_args, sizeof start_args, "%s", extra ? extra : "");
        state = RESUMING;
        pthread_t t;
        if (pthread_create(&t, NULL, resume_thread, NULL) == 0) {
            pthread_detach(t);
            return 0;
        }
        hv_state_discard(state_path);
        resumed = HV_RESUME_REFUSED;
    } else hv_state_sweep(state_path);
    run_machine();
    hv_android_add_boot_args(extra);
    return 0;
}

/* diagnose(dir): android/host/diag.c's report of this phone, as text; dir is where to try a file
   mapping (the app's files). Starts nothing; safe in any process. */
void hv_diagnose(FILE *f, const char *dir);
JNIEXPORT jstring JNICALL Java_dev_hayate_android_Native_diagnose(JNIEnv *env, jclass cls, jstring jdir) {
    (void)cls;
    char dir[512];
    jstr(env, jdir, dir, sizeof dir);
    char *buf = NULL;
    size_t len = 0;
    FILE *f = open_memstream(&buf, &len);
    if (!f) return (*env)->NewStringUTF(env, "diagnostics: open_memstream failed\n");
    hv_diagnose(f, dir);
    fclose(f);
    jstring s = (*env)->NewStringUTF(env, buf ? buf : "");
    free(buf);
    return s;
}

/* setEnv("NAME=value;NAME=value") before start. */
JNIEXPORT void JNICALL Java_dev_hayate_android_Native_setEnv(JNIEnv *env, jclass cls, jstring jwords) {
    (void)cls;
    char words[4096];
    jstr(env, jwords, words, sizeof words);
    char *save = NULL;
    for (char *w = strtok_r(words, ";", &save); w; w = strtok_r(NULL, ";", &save)) {
        char *eq = strchr(w, '=');
        if (!eq) continue;
        *eq = 0;
        while (*w == ' ') w++;
        if (!*w) continue;
        setenv(w, eq + 1, 1);
        LOG("env %s=%s", w, eq + 1);
    }
}

/* An engine knob changed while the Mac runs (hv_knob_set: every CPU flushes its translations). */
JNIEXPORT jint JNICALL Java_dev_hayate_android_Native_knob(JNIEnv *env, jclass cls, jstring jname, jint value) {
    (void)cls;
    const char *name = (*env)->GetStringUTFChars(env, jname, NULL);
    int r = 0;
    if (name && !strcmp(name, "HV_ADPF")) hv_adpf_set(value), r = 1; /* not the translator's: nothing to flush */
    else if (name && !strcmp(name, "HV_AFFINITY")) hv_affinity_set(value), r = 1;
    else if (name && !strcmp(name, "HV_BALLOON")) { /* MB the guest should hand back (the device: HV_BALLOON set at boot) */
        HvVirtioBalloon *b = hv_vm_board()->balloon;
        if (b && value >= 0) {
            fprintf(stderr, "hayate: balloon: the guest has handed over %llu MB; asking for %d MB\n",
                    (unsigned long long)(hv_virtio_balloon_actual(b) >> 20), (int)value);
            hv_virtio_balloon_set_target(b, (uint64_t)value << 20);
            r = 1;
        }
    } else if (name) r = hv_knob_set(hv_vm_machine(), name, value);
    if (name) {
        fprintf(stderr, "hayate: knob %s=%d %s\n", name, (int)value, r ? "set" : "unknown");
        (*env)->ReleaseStringUTFChars(env, jname, name);
    }
    return r;
}

/* The app's surface, or null when it goes away; once this returns the engine no longer draws to the old one. */
JNIEXPORT void JNICALL Java_dev_hayate_android_Native_setSurface(JNIEnv *env, jclass cls, jobject surface) {
    (void)cls;
    ANativeWindow *next = surface ? ANativeWindow_fromSurface(env, surface) : NULL;
    pthread_mutex_lock(&window_lock);
    hv_vm_set_display_layer(next);
    if (window) ANativeWindow_release(window);
    window = next;
    pthread_mutex_unlock(&window_lock);
}

/* ---- input: the USB keyboard, and the USB tablet (absolute: the pointer goes where a finger is) ---- */

static pthread_mutex_t pointer_lock = PTHREAD_MUTEX_INITIALIZER;
static int px = 0, py = 0, pointer_init = 0, buttons;

static HvXhci *usb(void) {
    HvVmapple *b = state == RUNNING ? hv_vm_board() : NULL;
    return b ? b->usb : NULL;
}

/* Under pointer_lock. */
static void send_pointer(int8_t wheel, int8_t pan) {
    if (!pointer_init) {
        px = (int)screen_w / 2;
        py = (int)screen_h / 2;
        pointer_init = 1;
    }
    if (px < 0) px = 0;
    if (py < 0) py = 0;
    if (px > (int)screen_w - 1) px = (int)screen_w - 1;
    if (py > (int)screen_h - 1) py = (int)screen_h - 1;
    uint16_t ax = (uint16_t)((uint64_t)px * 32767 / (screen_w > 1 ? screen_w - 1 : 1));
    uint16_t ay = (uint16_t)((uint64_t)py * 32767 / (screen_h > 1 ? screen_h - 1 : 1));
    hv_xhci_tablet(usb(), ax, ay, (uint8_t)buttons, wheel, pan);
}

JNIEXPORT void JNICALL Java_dev_hayate_android_Native_resizeDisplay(JNIEnv *env, jclass cls, jint width, jint height,
                                                                    jint width_mm, jint height_mm) {
    (void)env, (void)cls;
    if (state == RESUMING || state == SUSPENDING || state == SUSPENDED) return; /* the size is part of what is saved */
    uint32_t w = width > 0 ? ((uint32_t)width & ~7u) : 0;
    uint32_t h = height > 0 ? ((uint32_t)height & ~7u) : 0;
    if (w < 320) w = 320;
    if (h < 240) h = 240;
    if (w > 4096) w = 4096;
    if (h > 4096) h = 4096;
    uint32_t wmm = width_mm > 0 ? (uint32_t)width_mm : 0;
    uint32_t hmm = height_mm > 0 ? (uint32_t)height_mm : 0;
    pthread_mutex_lock(&pointer_lock);
    if (pointer_init && screen_w > 1 && screen_h > 1) {
        px = (int)((uint64_t)px * (w - 1) / (screen_w - 1));
        py = (int)((uint64_t)py * (h - 1) / (screen_h - 1));
    }
    screen_w = w;
    screen_h = h;
    if (px >= (int)screen_w) px = (int)screen_w - 1;
    if (py >= (int)screen_h) py = (int)screen_h - 1;
    pthread_mutex_unlock(&pointer_lock);
    HvVmapple *b = state == RUNNING ? hv_vm_board() : NULL;
    if (b && b->usb) {
        uint16_t tw = wmm > 0 ? (uint16_t)wmm : (uint16_t)((uint64_t)w * 254 / 1600);
        uint16_t th = hmm > 0 ? (uint16_t)hmm : (uint16_t)((uint64_t)h * 254 / 1600);
        hv_xhci_set_touch_size_mm(b->usb, tw, th);
    }
    if (b && b->pvg) {
        hv_pvg_lite_resize(b->pvg, w, h, wmm, hmm);
    } else {
        hv_pvg_lite_set_mode(w, h);
        hv_pvg_lite_set_size_mm(wmm, hmm);
    }
}

JNIEXPORT void JNICALL Java_dev_hayate_android_Native_key(JNIEnv *env, jclass cls, jint code, jboolean down) {
    (void)env, (void)cls;
    if (usb()) hv_vm_key((uint16_t)code, down);
}

JNIEXPORT void JNICALL Java_dev_hayate_android_Native_pointerTo(JNIEnv *env, jclass cls, jint x, jint y) {
    (void)env, (void)cls;
    if (!usb()) return;
    pthread_mutex_lock(&pointer_lock);
    px = x, py = y;
    pointer_init = 1;
    send_pointer(0, 0);
    pthread_mutex_unlock(&pointer_lock);
}

JNIEXPORT void JNICALL Java_dev_hayate_android_Native_pointerBy(JNIEnv *env, jclass cls, jint dx, jint dy) {
    (void)env, (void)cls;
    if (!usb()) return;
    pthread_mutex_lock(&pointer_lock);
    if (!pointer_init) {
        px = (int)screen_w / 2;
        py = (int)screen_h / 2;
        pointer_init = 1;
    }
    px += dx, py += dy;
    send_pointer(0, 0);
    pthread_mutex_unlock(&pointer_lock);
}

JNIEXPORT void JNICALL Java_dev_hayate_android_Native_mouseButton(JNIEnv *env, jclass cls, jint button, jboolean down) {
    (void)env, (void)cls;
    if (!usb()) return;
    int bit = 1 << (button < 0 ? 0 : button > 2 ? 2 : button);
    pthread_mutex_lock(&pointer_lock);
    buttons = down ? buttons | bit : buttons & ~bit;
    send_pointer(0, 0);
    pthread_mutex_unlock(&pointer_lock);
}

JNIEXPORT void JNICALL Java_dev_hayate_android_Native_wheel(JNIEnv *env, jclass cls, jint vertical, jint horizontal) {
    (void)env, (void)cls;
    if (!usb()) return;
    pthread_mutex_lock(&pointer_lock);
    while (vertical || horizontal) {
        int v = vertical < -127 ? -127 : vertical > 127 ? 127 : vertical;
        int h = horizontal < -127 ? -127 : horizontal > 127 ? 127 : horizontal;
        send_pointer((int8_t)v, (int8_t)h);
        vertical -= v, horizontal -= h;
    }
    pthread_mutex_unlock(&pointer_lock);
}

JNIEXPORT void JNICALL Java_dev_hayate_android_Native_touchFrame(JNIEnv *env, jclass cls, jintArray jids, jintArray jxs,
                                                                 jintArray jys, jintArray jstates, jint count) {
    (void)cls;
    HvXhci *u = usb();
    if (!u || !jids || !jxs || !jys || !jstates) return;
    if (count < 0) count = 0;
    if (count > HV_XHCI_TOUCH_MAX) count = HV_XHCI_TOUCH_MAX;
    jsize n_ids = (*env)->GetArrayLength(env, jids);
    jsize n_xs = (*env)->GetArrayLength(env, jxs);
    jsize n_ys = (*env)->GetArrayLength(env, jys);
    jsize n_st = (*env)->GetArrayLength(env, jstates);
    if (count > n_ids) count = n_ids;
    if (count > n_xs) count = n_xs;
    if (count > n_ys) count = n_ys;
    if (count > n_st) count = n_st;
    jint ids[HV_XHCI_TOUCH_MAX], xs[HV_XHCI_TOUCH_MAX], ys[HV_XHCI_TOUCH_MAX], states[HV_XHCI_TOUCH_MAX];
    if (count > 0) {
        (*env)->GetIntArrayRegion(env, jids, 0, count, ids);
        (*env)->GetIntArrayRegion(env, jxs, 0, count, xs);
        (*env)->GetIntArrayRegion(env, jys, 0, count, ys);
        (*env)->GetIntArrayRegion(env, jstates, 0, count, states);
    }
    HvTouchPoint pts[HV_XHCI_TOUCH_MAX];
    for (int i = 0; i < count; i++) {
        pts[i].id = (uint8_t)(ids[i] & 0xff);
        pts[i].state = (uint8_t)(states[i] & 7);
        int cx = xs[i] < 0 ? 0 : xs[i] > 32767 ? 32767 : xs[i];
        int cy = ys[i] < 0 ? 0 : ys[i] > 32767 ? 32767 : ys[i];
        pts[i].x = (uint16_t)cx;
        pts[i].y = (uint16_t)cy;
    }
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t ticks_100us = (uint64_t)ts.tv_sec * 10000ull + (uint64_t)(ts.tv_nsec / 100000);
    hv_xhci_touch(u, pts, count, (uint16_t)(ticks_100us & 0xffffu));
}

static void *power_release(void *unused) {
    (void)unused;
    usleep(200000);
    HvVmapple *b = hv_vm_board();
    if (b && b->gpio) hv_pl061_set_input(b->gpio, HV_PL061_POWER_PIN, 0);
    return NULL;
}

/* The power button (vmapple's GPIO pin 6), held 200 ms: macOS asks whether to shut down, restart or sleep. */
JNIEXPORT void JNICALL Java_dev_hayate_android_Native_powerButton(JNIEnv *env, jclass cls) {
    (void)env, (void)cls;
    HvVmapple *b = state == RUNNING ? hv_vm_board() : NULL;
    if (!b || !b->gpio) return;
    hv_pl061_set_input(b->gpio, HV_PL061_POWER_PIN, 1);
    pthread_t t;
    if (pthread_create(&t, NULL, power_release, NULL) == 0) pthread_detach(t);
}

/* 0 not started, 1 running, 2 stopped, 3 the Mac asked for a restart, 4 the Mac shut down, 5 being put back
   where it was suspended, 6 being suspended, 7 suspended. */
JNIEXPORT jint JNICALL Java_dev_hayate_android_Native_state(JNIEnv *env, jclass cls) {
    (void)env, (void)cls;
    return state;
}

JNIEXPORT jlong JNICALL Java_dev_hayate_android_Native_frames(JNIEnv *env, jclass cls) {
    (void)env, (void)cls;
    return state == NOT_STARTED ? 0 : (jlong)(boot_frames + hv_vm_gpu_frames());
}

JNIEXPORT jlong JNICALL Java_dev_hayate_android_Native_gpuFrames(JNIEnv *env, jclass cls) {
    (void)env, (void)cls;
    return state == NOT_STARTED ? 0 : (jlong)hv_vm_gpu_frames();
}

JNIEXPORT jboolean JNICALL Java_dev_hayate_android_Native_bootFrame(JNIEnv *env, jclass cls, jintArray jwh, jobject jbuf) {
    (void)cls;
    if (state == NOT_STARTED || hv_vm_gpu_frames() > 0) return JNI_FALSE;
    HvBootDisplay bd;
    if (hv_vm_boot_display(&bd) != 0 || !bd.pixels || bd.width == 0 || bd.height == 0) return JNI_FALSE;
    if (hv_vm_gpu_frames() > 0) return JNI_FALSE;
    if (jwh && (*env)->GetArrayLength(env, jwh) >= 2) {
        jint wh[2] = {(jint)bd.width, (jint)bd.height};
        (*env)->SetIntArrayRegion(env, jwh, 0, 2, wh);
    }
    if (!jbuf) return JNI_TRUE;
    uint8_t *dst = (uint8_t *)(*env)->GetDirectBufferAddress(env, jbuf);
    jlong cap = (*env)->GetDirectBufferCapacity(env, jbuf);
    jlong need = (jlong)bd.width * (jlong)bd.height * 4;
    if (!dst || cap < need) return JNI_FALSE;
    for (uint32_t y = 0; y < bd.height; y++) {
        const uint8_t *src = bd.pixels + (size_t)y * bd.stride;
        uint8_t *out = dst + (size_t)y * bd.width * 4;
        for (uint32_t x = 0; x < bd.width; x++) {
            out[x * 4 + 0] = src[x * 4 + 2];
            out[x * 4 + 1] = src[x * 4 + 1];
            out[x * 4 + 2] = src[x * 4 + 0];
            out[x * 4 + 3] = 0xff;
        }
    }
    boot_frames++;
    return JNI_TRUE;
}

/* The serial console's last n lines. */
JNIEXPORT jstring JNICALL Java_dev_hayate_android_Native_console(JNIEnv *env, jclass cls, jint n) {
    (void)cls;
    pthread_mutex_lock(&console_lock);
    unsigned k = n < 0 ? 0 : (unsigned)n > console_count ? console_count : (unsigned)n;
    size_t cap = 1;
    for (unsigned i = 0; i < k; i++) {
        const char *l = console[(console_next + CONSOLE_LINES - k + i) % CONSOLE_LINES];
        cap += (l ? strlen(l) : 0) + 1;
    }
    cap += partial_len + 1;
    char *text = malloc(cap), *o = text;
    for (unsigned i = 0; text && i < k; i++) {
        const char *l = console[(console_next + CONSOLE_LINES - k + i) % CONSOLE_LINES];
        if (i) *o++ = '\n';
        size_t len = l ? strlen(l) : 0;
        memcpy(o, l ? l : "", len);
        o += len;
    }
    if (text && partial_len) {
        if (o != text) *o++ = '\n';
        memcpy(o, partial, partial_len);
        o += partial_len;
    }
    if (text) *o = 0;
    pthread_mutex_unlock(&console_lock);
    jstring s = (*env)->NewStringUTF(env, text ? text : "");
    free(text);
    return s;
}

/* Queries the system Vulkan physical device properties without linking libvulkan.so.
 * Keeps libvulkan.so open once loaded to avoid OEM Vulkan driver teardown bugs on dlclose.
 * Returns "deviceName|vendorId|apiMajor.apiMinor.apiPatch|driverVersion" or "". */
JNIEXPORT jstring JNICALL Java_dev_hayate_android_Native_gpuInfo(JNIEnv *env, jclass cls) {
    (void)cls;
    char out[512] = "";
    static void *cached_lib;
    static pthread_mutex_t vk_mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&vk_mu);
    if (!cached_lib) cached_lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    void *lib = cached_lib;
    pthread_mutex_unlock(&vk_mu);
    if (!lib) return (*env)->NewStringUTF(env, "");
    typedef void (*PfnVoid)(void);
    typedef PfnVoid (*PfnGipa)(void *, const char *);
    PfnGipa gipa = (PfnGipa)dlsym(lib, "vkGetInstanceProcAddr");
    if (!gipa) return (*env)->NewStringUTF(env, "");

    typedef struct {
        uint32_t sType;
        const void *pNext;
        uint32_t flags;
        const void *pApplicationInfo;
        uint32_t enabledLayerCount;
        const char *const *ppEnabledLayerNames;
        uint32_t enabledExtensionCount;
        const char *const *ppEnabledExtensionNames;
    } VkInstCreate;
    typedef int32_t (*PfnCreateInst)(const VkInstCreate *, const void *, void **);
    typedef void (*PfnDestroyInst)(void *, const void *);
    typedef int32_t (*PfnEnumDevs)(void *, uint32_t *, void **);
    typedef void (*PfnGetProps)(void *, void *);

    PfnCreateInst createInst = (PfnCreateInst)gipa(NULL, "vkCreateInstance");
    if (createInst) {
        VkInstCreate ci;
        memset(&ci, 0, sizeof ci);
        ci.sType = 1; /* VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO */
        void *inst = NULL;
        if (createInst(&ci, NULL, &inst) == 0 && inst) {
            PfnEnumDevs enumDevs = (PfnEnumDevs)gipa(inst, "vkEnumeratePhysicalDevices");
            PfnGetProps getProps = (PfnGetProps)gipa(inst, "vkGetPhysicalDeviceProperties");
            PfnDestroyInst destroyInst = (PfnDestroyInst)gipa(inst, "vkDestroyInstance");
            uint32_t count = 1;
            void *pdev = NULL;
            if (enumDevs && getProps && enumDevs(inst, &count, &pdev) >= 0 && count > 0 && pdev) {
                /* VkPhysicalDeviceProperties: apiVersion(0), driverVersion(4), vendorID(8),
                 * deviceID(12), deviceType(16), deviceName[256](20) */
                uint8_t props[1024];
                memset(props, 0, sizeof props);
                getProps(pdev, props);
                uint32_t apiVer = *(uint32_t *)(props + 0);
                uint32_t drvVer = *(uint32_t *)(props + 4);
                uint32_t vendorId = *(uint32_t *)(props + 8);
                char name[256];
                memcpy(name, props + 20, 255);
                name[255] = 0;
                snprintf(out, sizeof out, "%s|0x%04x|%u.%u.%u|%u",
                         name, vendorId,
                         (apiVer >> 22) & 0x7fu, (apiVer >> 12) & 0x3ffu, apiVer & 0xfffu,
                         drvVer);
            }
            if (destroyInst) destroyInst(inst, NULL);
        }
    }
    return (*env)->NewStringUTF(env, out);
}

JNIEXPORT void JNICALL Java_dev_hayate_android_Native_trimMemory(JNIEnv *env, jclass cls, jint level) {
    (void)env, (void)cls;
    hv_balloon_auto_trim((int)level);
}

JNIEXPORT jboolean JNICALL Java_dev_hayate_android_Native_micWanted(JNIEnv *env, jclass cls) {
    (void)env, (void)cls;
    return hv_audio_mic_wanted() != 0;
}

JNIEXPORT void JNICALL Java_dev_hayate_android_Native_micAllowed(JNIEnv *env, jclass cls) {
    (void)env, (void)cls;
    hv_audio_mic_allowed();
}

/* ---- A new Mac: its files, the boot ROM from Apple, and macOS restored on it (HomeActivity's New Mac) ---- */

/* A new machine's files in dir (a sparse disk of disk_gb, a blank auxiliary storage, machine.json with
   a new ECID): null, or why not. */
JNIEXPORT jstring JNICALL Java_dev_hayate_android_Native_makeMachine(JNIEnv *env, jclass cls, jstring jdir, jint disk_gb) {
    (void)cls;
    char dir[1024], err[512];
    jstr(env, jdir, dir, sizeof dir);
    uint64_t ecid;
    if (hv_android_make_machine(dir, (uint64_t)disk_gb, &ecid, err, sizeof err) != 0) return (*env)->NewStringUTF(env, err);
    return NULL;
}

/* The boot ROM (AVPBooter.vmapple2.bin) from Apple, a few MB out of a restore image: true when it is
   there and checked. */
JNIEXPORT jboolean JNICALL Java_dev_hayate_android_Native_fetchRom(JNIEnv *env, jclass cls, jstring jpath) {
    (void)cls;
    char path[1024];
    jstr(env, jpath, path, sizeof path);
    return hv_rom_fetch(path) == 0;
}

static volatile int install_step = -1;
static volatile double install_progress;

static void on_install_progress(int step, double p, void *user) {
    (void)user;
    install_step = step;
    install_progress = p;
    static int last = -1, lastpct = -1;
    int pct = (int)(p * 100);
    if (step != last || pct / 5 != lastpct / 5) {
        fprintf(stderr, "hayate: install step %d %d%%\n", step, pct);
        last = step, lastpct = pct;
    }
}

/* Installs macOS from ipsw on a new machine (made by makeMachine): its ROM boots in DFU mode and the
   restore runs over its USB port, as Virtualization.framework's installer does. Null, or why it could
   not start; then installStep and installProgress follow it. The process runs no other machine. */
JNIEXPORT jstring JNICALL Java_dev_hayate_android_Native_install(JNIEnv *env, jclass cls, jstring jdir, jstring jipsw, jstring jwork,
                                                                jint ram_mb, jint cpus, jstring jlog) {
    (void)cls;
    if (state != NOT_STARTED) return (*env)->NewStringUTF(env, "A Mac has already run in this process.");
    char dir[1024], ipsw[1024], work[1024], log[1024], err[256];
    jstr(env, jdir, dir, sizeof dir), jstr(env, jipsw, ipsw, sizeof ipsw), jstr(env, jwork, work, sizeof work), jstr(env, jlog, log, sizeof log);
    int fd = open(log, O_WRONLY | O_CREAT | O_APPEND, 0644); /* after the app's own lines (NewMacActivity starts it) */
    if (fd >= 0) {
        dup2(fd, 1);
        dup2(fd, 2);
        close(fd);
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    uint64_t ecid = 0;
    char p[1200];
    snprintf(p, sizeof p, "%s/machine.json", dir);
    FILE *f = fopen(p, "r");
    if (f) {
        char json[4096];
        size_t n = fread(json, 1, sizeof json - 1, f);
        json[n] = 0;
        fclose(f);
        char *e = strstr(json, "\"ecid\"");
        if (e) {
            e += 6;
            while (*e && (*e < '0' || *e > '9')) e++;
            ecid = strtoull(e, NULL, 10);
        }
    }
    if (!ecid) return (*env)->NewStringUTF(env, "The new Mac has no ECID in its machine.json.");
    set_default("HV_RAM_FILE", "memfd"); /* or a file on storage (setEnv before install) */
    set_default("HV_RAM_NO_PREFAULT", "1");
    setenv("HV_WRITE_CACHE", "0", 1); /* the ~15 GB the restore writes: straight on (host/disk.c) */
    setenv("TMPDIR", work, 1);        /* the restore tools' scratch files */
    set_default("HV_RESTORE_BOOT_ARGS", "serial=3 -v"); /* the restore kernel's log, in the log */
    mkdir(work, 0755);
    char rom[1200], disk[1200], aux[1200];
    snprintf(rom, sizeof rom, "%s/AVPBooter.vmapple2.bin", dir);
    snprintf(disk, sizeof disk, "%s/disk.img", dir);
    snprintf(aux, sizeof aux, "%s/auxiliary.bin", dir);
    HvVmConfig vc = {.rom = rom, .disk = disk, .aux = aux, .aux_offset = 16384, .ecid = ecid, .ram_mb = (uint64_t)ram_mb,
                     .ncpus = cpus, .log = 1, .installer = 1, .no_net = 1, .no_sound = 1};
    fprintf(stderr, "hayate: installing %s on %s with %d CPUs, %d MB RAM\n", ipsw, dir, cpus, ram_mb);
    log_host_cpu();
    if (hv_vm_create(&vc, err, sizeof err) != 0) {
        fprintf(stderr, "hayate: %s\n", err);
        return (*env)->NewStringUTF(env, err);
    }
    hv_vm_machine()->chain = 1;
    install_step = 0;
    install_progress = 0;
    if (hv_install_start(hv_vm_board()->vusb, ipsw, work, ecid, on_install_progress, NULL) != 0)
        return (*env)->NewStringUTF(env, "The installer could not start.");
    LOG("installing macOS from %s in %s", ipsw, dir);
    clock_gettime(CLOCK_MONOTONIC, &started_at);
    state = RUNNING;
    hv_vm_start(1, on_machine_exit);
    return NULL;
}

/* Why the machine stopped ("" while it runs). */
JNIEXPORT jstring JNICALL Java_dev_hayate_android_Native_stopReason(JNIEnv *env, jclass cls) {
    (void)cls;
    return (*env)->NewStringUTF(env, stop_reason);
}

/* The install's step (installDone when it finished, installFailed when it failed, -1 before it
   started) and that step's progress, 0 to 1. */
JNIEXPORT jint JNICALL Java_dev_hayate_android_Native_installStep(JNIEnv *env, jclass cls) {
    (void)env, (void)cls;
    return install_step;
}

JNIEXPORT jdouble JNICALL Java_dev_hayate_android_Native_installProgress(JNIEnv *env, jclass cls) {
    (void)env, (void)cls;
    return install_progress;
}

JNIEXPORT jint JNICALL Java_dev_hayate_android_Native_installDone(JNIEnv *env, jclass cls) {
    (void)env, (void)cls;
    return HV_INSTALL_DONE;
}

JNIEXPORT jint JNICALL Java_dev_hayate_android_Native_installFailed(JNIEnv *env, jclass cls) {
    (void)env, (void)cls;
    return HV_INSTALL_FAILED;
}

/* Stops the machine at once (on_machine_exit flushes the disks): an install cancelled. */
JNIEXPORT void JNICALL Java_dev_hayate_android_Native_stop(JNIEnv *env, jclass cls) {
    (void)env, (void)cls;
    if (state == RUNNING) hv_vm_stop();
}
