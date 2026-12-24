#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "roam_host_android.h"
#include "roam_core.h"
#include "roam_plat.h"
#include "roam_affinity.h"
#include "roam_powervr.h"
#include "../asi/asi_loader.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <math.h>
#include <errno.h>
#include <stdarg.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <time.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <dlfcn.h>
#include <sched.h>
#include <dirent.h>
#include <signal.h>
#include <setjmp.h>
#include <limits.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <jni.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

ptrdiff_t *g_p_mem_base = NULL;
uint32_t  *g_p_esp = NULL;
uint32_t  *g_p_eax = NULL;
uint32_t  *g_p_ecx = NULL;
uint32_t  *g_p_edx = NULL;
uint32_t  *g_p_ebp = NULL;
uint32_t  *g_p_ebx = NULL;
uint32_t  *g_p_esi = NULL;
uint32_t  *g_p_edi = NULL;
recomp_func_t (*g_p_recomp_lookup)(uint32_t va) = NULL;
int (*g_p_guest_is_readable)(uint32_t va, uint32_t bytes) = NULL;
typedef uint8_t (*guest_mem_accessible_fn)(const void *self, uint32_t va, size_t bytes, uint8_t writable);
static guest_mem_accessible_fn s_fn_guest_accessible = NULL;
static void **s_pp_guest_memory = NULL;
static uintptr_t s_lib_base = 0;
static uint32_t s_display_w = 0, s_display_h = 0;

static int s_probe_pipe[2] = { -1, -1 };
static pthread_mutex_t s_probe_mu = PTHREAD_MUTEX_INITIALIZER;

static inline int probe_mem_readable(const void *ptr, size_t n) {
    if (!ptr) return 0;
    pthread_mutex_lock(&s_probe_mu);
    if (s_probe_pipe[0] < 0) {
        if (pipe2(s_probe_pipe, O_CLOEXEC | O_NONBLOCK) != 0) {
            pthread_mutex_unlock(&s_probe_mu);
            return 1;
        }
    }
    const uint8_t *p = (const uint8_t *)ptr;
    char dummy;
    ssize_t r1 = write(s_probe_pipe[1], p, 1);
    if (r1 != 1) {
        pthread_mutex_unlock(&s_probe_mu);
        return 0;
    }
    (void)read(s_probe_pipe[0], &dummy, 1);

    if (n > 1) {
        ssize_t r2 = write(s_probe_pipe[1], p + n - 1, 1);
        if (r2 != 1) {
            pthread_mutex_unlock(&s_probe_mu);
            return 0;
        }
        (void)read(s_probe_pipe[0], &dummy, 1);
    }
    pthread_mutex_unlock(&s_probe_mu);
    return 1;
}

int roam_android_mem_readable(uint32_t a, uint32_t n) {
    if (!g_p_mem_base || !*g_p_mem_base || !g_p_esp || *g_p_esp == 0) return 0;
    if (a < 0x00010000u || (uint64_t)a + n < 0x00010000u || (uint64_t)a + n > 0x100000000ULL) return 0;
    if (g_p_guest_is_readable) {
        return g_p_guest_is_readable(a, n);
    }
    if (s_fn_guest_accessible && s_pp_guest_memory) {
        void *mem = *s_pp_guest_memory;
        if (mem && *(uintptr_t *)mem == (uintptr_t)(*g_p_mem_base)) {
            return s_fn_guest_accessible(mem, a, (size_t)n, 0u) ? 1 : 0;
        }
    }
    return probe_mem_readable(GPTR(a), n);
}

int nfs_bind_to_perf_cores(void);

#ifdef ROAM_CORE_RUST
extern int nfs_rust_crowd_is_suppressed(void);
extern void nfs_rust_set_crowd_suppression(int enable);
extern uint32_t nfs_rust_filter_crowd_setting(uint32_t val);
extern int nfs_rust_apply_crowd_suppression(uint8_t *mem_base);
extern uint32_t nfs_rust_crowd_suppressed_frames(void);
extern int nfs_rust_apply_engine_pacing(uint8_t *mem_base, float real_elapsed);
extern void nfs_rust_set_contrast_mode(uint32_t mode);
extern uint32_t nfs_rust_get_contrast_mode(void);
#else
static inline void nfs_rust_set_crowd_suppression(int enable) { (void)enable; }
static inline int nfs_rust_apply_engine_pacing(uint8_t *mem_base, float real_elapsed) { (void)mem_base; (void)real_elapsed; return 0; }
#endif

#define G_CARPOOL_KB     0x007fa9d4u
#define CARPOOL_KB       48000
#define G_RIDE_SLOT_CAP  0x0061c744u

static int g_carpool_patched = 0;
static _Atomic int s_null_page_protected = 0;
static _Atomic int g_hooks_installed = 0;
static pthread_mutex_t s_hooks_mu = PTHREAD_MUTEX_INITIALIZER;
static void roam_android_install_hooks(void);


static void roam_android_protect_guest_null_page(void) {
    if (atomic_load(&s_null_page_protected) || !g_p_mem_base || !*g_p_mem_base) return;
    long page_sz = sysconf(_SC_PAGESIZE);
    if (page_sz <= 0) page_sz = 16384;
    size_t null_protect_sz = ((65536 + (size_t)page_sz - 1) / (size_t)page_sz) * (size_t)page_sz;
    if (mprotect((void *)(*g_p_mem_base), null_protect_sz, PROT_READ | PROT_WRITE) == 0) {
        atomic_store(&s_null_page_protected, 1);
        __android_log_print(ANDROID_LOG_INFO, "NFSU2",
            "Protected guest null page at %p (%zu bytes) as PROT_READ|PROT_WRITE for null-deref tolerance",
            (void *)(*g_p_mem_base), null_protect_sz);
    } else {
        __android_log_print(ANDROID_LOG_WARN, "NFSU2",
            "Failed to mprotect guest null page at %p: %s",
            (void *)(*g_p_mem_base), strerror(errno));
    }
}

static void *guest_null_page_guard_worker(void *arg) {
    (void)arg;
    for (int i = 0; i < 2000 && !atomic_load(&s_null_page_protected); i++) {
        roam_android_init_symbols();
        if (g_p_mem_base && *g_p_mem_base != 0) {
            roam_android_protect_guest_null_page();
            if (atomic_load(&s_null_page_protected)) break;
        }
        usleep(5000); // 5 ms
    }
    return NULL;
}

static struct sigaction s_old_sa_segv;
static _Atomic int s_segv_handler_installed = 0;

static void guest_null_segv_handler(int sig, siginfo_t *si, void *ucontext) {
    if (sig == SIGSEGV && si && g_p_mem_base && *g_p_mem_base != 0) {
        uintptr_t fault_addr = (uintptr_t)si->si_addr;
        uintptr_t base = (uintptr_t)(*g_p_mem_base);
        // Intercept any fault within the first 64KB of guest address space (null pointer field access)
        if (fault_addr >= base && fault_addr < base + 65536) {
            long page_sz = sysconf(_SC_PAGESIZE);
            if (page_sz <= 0) page_sz = 16384;
            size_t null_protect_sz = ((65536 + (size_t)page_sz - 1) / (size_t)page_sz) * (size_t)page_sz;
            if (mprotect((void *)base, null_protect_sz, PROT_READ | PROT_WRITE) == 0) {
                atomic_store(&s_null_page_protected, 1);
                __android_log_print(ANDROID_LOG_INFO, "NFSU2",
                    "SIGSEGV recovered: protected guest null page at %p (%zu bytes) for fault addr %p",
                    (void *)base, null_protect_sz, (void *)fault_addr);
                return; // Safely re-execute the faulting instruction
            }
        }
    }

    // Forward other crashes to original signal handler (debuggerd / crash logger)
    if (s_old_sa_segv.sa_flags & SA_SIGINFO) {
        if (s_old_sa_segv.sa_sigaction) {
            s_old_sa_segv.sa_sigaction(sig, si, ucontext);
            return;
        }
    } else if (s_old_sa_segv.sa_handler && s_old_sa_segv.sa_handler != SIG_DFL && s_old_sa_segv.sa_handler != SIG_IGN) {
        s_old_sa_segv.sa_handler(sig);
        return;
    }

    signal(sig, SIG_DFL);
    raise(sig);
}

static void install_guest_null_fault_guard(void) {
    if (atomic_exchange(&s_segv_handler_installed, 1) != 0) return;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = guest_null_segv_handler;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGSEGV, &sa, &s_old_sa_segv) != 0) {
        __android_log_print(ANDROID_LOG_WARN, "NFSU2", "Failed to install guest null SIGSEGV handler: %s", strerror(errno));
    } else {
        __android_log_print(ANDROID_LOG_INFO, "NFSU2", "Installed guest null SIGSEGV recovery guard");
    }
}

static inline void roam_android_patch_carpool(void) {
    if (!g_carpool_patched && g_p_esp && *g_p_esp && rh_mem_committed(G_CARPOOL_KB, 12)) {
        for (int i = 0; i < 3; ++i) {
            uint32_t addr = G_CARPOOL_KB + (uint32_t)i * 4u;
            if (MR32(addr) < CARPOOL_KB) {
                MR32(addr) = CARPOOL_KB;
            }
        }
        if (rh_mem_committed(G_RIDE_SLOT_CAP, 1) && MR8(G_RIDE_SLOT_CAP) == 0x16) {
            MR8(G_RIDE_SLOT_CAP) = 0x7f; // expand CarLoadedRideInfoSlotPool from 22 to 127
        }
        if (rh_mem_committed(0x007F6DE8u, 8) && MR32(0x007F6DE8u) == 0x5b9d88b9u) {
            if (MR32(0x007F6DECu) < 524288u) {
                MR32(0x007F6DECu) = 524288u; // Expand LanguageMemoryPool headroom to 512KB for Spanish (280KB)
            }
        }
        g_carpool_patched = 1;
    }
}

int roam_android_init_symbols(void) {
    if (!g_p_mem_base) {
        void *h = dlopen("libnfsu2_android.so", RTLD_NOLOAD | RTLD_GLOBAL);
        if (!h) h = dlopen("libnfsu2_android.so", RTLD_LAZY | RTLD_GLOBAL);
        if (!h) h = RTLD_DEFAULT;

        g_p_mem_base = (ptrdiff_t *)dlsym(h, "g_mem_base");
        g_p_recomp_lookup = (recomp_func_t (*)(uint32_t))dlsym(h, "recomp_lookup");
        g_p_esp = (uint32_t *)dlsym(h, "g_esp");
        g_p_eax = (uint32_t *)dlsym(h, "g_eax");
        g_p_ecx = (uint32_t *)dlsym(h, "g_ecx");
        g_p_edx = (uint32_t *)dlsym(h, "g_edx");
        g_p_ebp = (uint32_t *)dlsym(h, "g_ebp");
        g_p_ebx = (uint32_t *)dlsym(h, "g_ebx");
        g_p_esi = (uint32_t *)dlsym(h, "g_esi");
        g_p_edi = (uint32_t *)dlsym(h, "g_edi");
        g_p_guest_is_readable = (int (*)(uint32_t, uint32_t))dlsym(h, "guest_is_readable");
        s_fn_guest_accessible = (guest_mem_accessible_fn)dlsym(h, "_ZNK11GuestMemory10accessibleEjmb");
        if (!s_lib_base && g_p_recomp_lookup) {
            Dl_info dlinfo;
            if (dladdr((void *)g_p_recomp_lookup, &dlinfo) && dlinfo.dli_fbase) {
                s_lib_base = (uintptr_t)dlinfo.dli_fbase;
            }
        }
        if (s_lib_base && !s_pp_guest_memory) {
            s_pp_guest_memory = (void **)(s_lib_base + 0x97e7d10u);
        }
    }

    if (g_p_mem_base && *g_p_mem_base != 0) {
        roam_android_protect_guest_null_page();
    }

    if (!g_hooks_installed && g_p_recomp_lookup) {
        roam_android_install_hooks();
    }

    if (g_p_mem_base && *g_p_mem_base != 0 && g_p_esp && *g_p_esp != 0) {
        if (!g_carpool_patched) roam_android_patch_carpool();
        return 1;
    }
    return 0;
}

static int             g_fd = -1;
static pthread_t       g_thr;
static int             g_thr_on = 0;
static atomic_int      g_stop = 0;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static rc_session     *g_s = NULL;
static roam_plat_cfg   g_cfg;
static roam_plat_stats g_st;
static long            g_frame_count = 0;
static char            g_room_name[64] = "FREEROAM";
static char            g_player_name[64] = "Racer";
static char            g_peers_str[256] = "127.0.0.1:47211";
static int             g_ghost_mode = 1;

/* Quick Chat state */
static atomic_int      g_say_pick = -1;
static int             g_qc_open = -1;
static int64_t         g_qc_open_until = 0;
static int             g_qc_armed = 1;

/* Horn state */
static atomic_int      g_horn_held = 0;

int roam_android_horn_held(void) {
    return atomic_load(&g_horn_held);
}

static void roam_apply_gamepad_layout(int is_ps2);

static JavaVM         *g_jvm = NULL;
static jclass          g_client_class = NULL;
static jmethodID       g_mid_on_said = NULL;
static jmethodID       g_mid_on_send = NULL;
static jmethodID       g_mid_on_lan_udp_send = NULL;
static jmethodID       g_mid_on_lan_udp_bind = NULL;
static jclass          g_game_activity_class = NULL;
static jmethodID       g_mid_fetch_news = NULL;
static uint32_t        g_hub_ip = 0;
static atomic_uint     g_room_gen = 0;
static atomic_uint     g_name_gen = 0;
static _Atomic int     g_switch_connected = 0;
static _Atomic uint32_t g_switch_vip = 0;
static void            lobby_frame_tick(void);
__attribute__((visibility("default"))) void nfs_roam_frame_tick(void);

void roam_plat_lock(void)   { pthread_mutex_lock(&g_mu); }
void roam_plat_unlock(void) { pthread_mutex_unlock(&g_mu); }

int64_t roam_plat_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

long roam_android_frame_no(void) {
    return g_frame_count;
}

uint32_t roam_plat_random(void) {
    static unsigned int seed = 123456789;
    seed = seed * 1664525u + 1013904223u;
    return seed ? seed : 1u;
}

void roam_plat_notice(const char *name, const char *what) {
    __android_log_print(ANDROID_LOG_INFO, "NFSU2-Roam", "Notice: %s%s", name ? name : "", what ? what : "");
}

int roam_plat_lobby(const char *json) { (void)json; return 0; }
int roam_plat_solid(void) { return g_ghost_mode ? 0 : 1; }
int roam_plat_quickchat(void) { return 1; }
int roam_plat_say_pick(void) { return atomic_exchange(&g_say_pick, -1); }

int roam_plat_said(const char *json) {
    if (!json || !g_jvm || !g_client_class || !g_mid_on_said) return 1;
    JNIEnv *env = NULL;
    int attached = 0;
    if ((*g_jvm)->GetEnv(g_jvm, (void **)&env, JNI_VERSION_1_6) != JNI_OK) {
        if ((*g_jvm)->AttachCurrentThread(g_jvm, &env, NULL) == 0) {
            attached = 1;
        } else {
            return 1;
        }
    }
    jstring jJson = (*env)->NewStringUTF(env, json);
    if (jJson) {
        (*env)->CallStaticVoidMethod(env, g_client_class, g_mid_on_said, jJson);
        (*env)->DeleteLocalRef(env, jJson);
    }
    if (attached) {
        (*g_jvm)->DetachCurrentThread(g_jvm);
    }
    return 1;
}

void roam_plat_say_marks(const uint32_t *ids, const float *xys, int n) { (void)ids; (void)xys; (void)n; }

static uint32_t g_crew_gen = 1;
static char g_last_crew_str[256] = "";

uint32_t roam_plat_crews(uint32_t crews[RC_CREW_MAX], uint32_t rgb[RC_CREW_MAX]) {
    const char *env_crew = getenv("NFSU2_ROAM_CREW");
    if (!env_crew || !*env_crew) return 0;

    static const uint32_t default_rgb[RC_CREW_MAX] = { 0x3cd2ff, 0xff50c8, 0xa078ff, 0xff4646 };
    char copy[256];
    strncpy(copy, env_crew, sizeof copy - 1);
    copy[sizeof copy - 1] = 0;

    char *token = strtok(copy, ",;");
    int count = 0;
    while (token && count < RC_CREW_MAX) {
        while (*token == ' ' || *token == '\t') token++;
        char *end = token + strlen(token);
        while (end > token && (*(end - 1) == ' ' || *(end - 1) == '\t')) *(--end) = 0;
        if (*token) {
            uint32_t h = rc_room_hash(token);
            if (h) {
                crews[count] = h;
                rgb[count] = default_rgb[count % 4];
                count++;
            }
        }
        token = strtok(NULL, ",;");
    }
    for (int i = count; i < RC_CREW_MAX; i++) {
        crews[i] = 0;
        rgb[i] = 0;
    }
    if (strcmp(g_last_crew_str, env_crew) != 0) {
        strncpy(g_last_crew_str, env_crew, sizeof g_last_crew_str - 1);
        g_crew_gen++;
    }
    return g_crew_gen;
}

int roam_plat_test_mode(void) { return 0; }
int roam_plat_friend(const char *json) { (void)json; return 0; }
int roam_plat_battle(const char *json) { (void)json; return 0; }
int roam_plat_flying(const char *json) { (void)json; return 0; }
uint32_t roam_plat_room(char name[64]) {
    uint32_t gen = atomic_load(&g_room_gen);
    if (!gen) return 0;
    roam_plat_lock();
    snprintf(name, 64, "%s", g_room_name);
    roam_plat_unlock();
    return gen;
}
uint32_t roam_plat_name(char out[33]) {
    uint32_t gen = atomic_load(&g_name_gen);
    if (!gen) return 0;
    roam_plat_lock();
    snprintf(out, 33, "%s", g_player_name);
    roam_plat_unlock();
    return gen;
}

void look_eye(float *e, float *f) {
    if (g_p_mem_base && *g_p_mem_base && g_p_esp && *g_p_esp) {
        if (!rh_mem_committed(SPLIT_PLAYERS_INDEX, 4)) return;
        uint32_t pl = MR32(SPLIT_PLAYERS_INDEX);
        uint32_t mover = (pl && rh_mem_committed(pl + 0x238u, 4)) ? MR32(pl + 0x238u) : 0;
        uint32_t cam = (mover && rh_mem_committed(mover + 0x40u, 4)) ? MR32(mover + 0x40u) : 0;
        if (cam && rh_mem_committed(cam + 0x40u, 32)) {
            if (e) memcpy(e, GPTR(cam + 0x40u), 12);
            if (f) memcpy(f, GPTR(cam + 0x50u), 12);
        }
    }
}

const char *roam_ip_str(uint32_t ip, char *b) {
    snprintf(b, 16, "%u.%u.%u.%u", ip >> 24, (ip >> 16) & 255u, (ip >> 8) & 255u, ip & 255u);
    return b;
}

void roam_plat_get_stats(roam_plat_stats *o) {
    roam_plat_lock();
    *o = g_st;
    roam_plat_unlock();
}

const char *roam_opt(const char *name) {
    if (!name) return NULL;
    if (!strcmp(name, "Room") || !strcmp(name, "NFSU2_ROAM_ROOM")) return g_room_name;
    if (!strcmp(name, "Name") || !strcmp(name, "NFSU2_ROAM_NAME")) return g_player_name;
    if (!strcmp(name, "Port") || !strcmp(name, "NFSU2_ROAM_PORT")) return "47210";
    if (!strcmp(name, "Peers") || !strcmp(name, "NFSU2_ROAM_PEERS")) return g_peers_str;
    if (!strcmp(name, "Enable") || !strcmp(name, "NFSU2_ROAM")) return "1";
    if (!strcmp(name, "Collide") || !strcmp(name, "NFSU2_ROAM_COLLIDE")) return g_ghost_mode ? "0" : "1";
    if (!strcmp(name, "NFSU2_ROAM_HUB")) return g_hub_ip ? "1" : "0";
    return getenv(name);
}

void roam_log(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    __android_log_print(ANDROID_LOG_INFO, "NFSU2-Roam", "%s", buf);
}

rh_file *rh_fopen(const char *path) { return (rh_file *)fopen(path, "w"); }
int rh_fprintf(rh_file *f, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = vfprintf((FILE *)f, fmt, ap);
    va_end(ap);
    return r;
}
void rh_fflush(rh_file *f) { fflush((FILE *)f); }

/* Sending packets over UDP */
static void do_send(uint32_t ip, uint16_t port, const uint8_t *buf, int len) {
    if (g_fd < 0 || !buf || len <= 0) return;
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    sa.sin_addr.s_addr = htonl(ip);
    ssize_t n = sendto(g_fd, buf, (size_t)len, 0, (struct sockaddr *)&sa, sizeof sa);
    if (n == len) {
        g_st.sent++;
        g_st.sent_bytes += (uint64_t)len;
    } else {
        g_st.send_err++;
    }
}

static void io_send(void *u, uint32_t ip, uint16_t port, const uint8_t *buf, int len) {
    (void)u;
    if (!buf || len <= 0) return;

    if (g_jvm && g_client_class && g_mid_on_send) {
        JNIEnv *env = NULL;
        int attached = 0;
        jint res = (*g_jvm)->GetEnv(g_jvm, (void **)&env, JNI_VERSION_1_6);
        if (res == JNI_EDETACHED) {
            if ((*g_jvm)->AttachCurrentThread(g_jvm, &env, NULL) == 0) {
                attached = 1;
            }
        }
        if (env) {
            jbyteArray jData = (*env)->NewByteArray(env, len);
            if (jData) {
                (*env)->SetByteArrayRegion(env, jData, 0, len, (const jbyte *)buf);
                (*env)->CallStaticVoidMethod(env, g_client_class, g_mid_on_send, (jint)ip, (jint)port, jData);
                (*env)->DeleteLocalRef(env, jData);
            }
            if (attached) {
                (*g_jvm)->DetachCurrentThread(g_jvm);
            }
            g_st.sent++;
            g_st.sent_bytes += (uint64_t)len;
            return;
        }
    }

    do_send(ip, port, buf, len);
}

static void io_broadcast(void *u, uint16_t port, const uint8_t *buf, int len) {
    (void)u;
    io_send(NULL, 0xFFFFFFFFu, port, buf, len);
}

extern void roam_game_event(int ev, int peer, const char *text);
static void io_event(void *u, int ev, int peer, const char *text) {
    (void)u;
    roam_game_event(ev, peer, text);
}

/* Background Network Thread */
static void *net_thread(void *arg) {
    (void)arg;
    uint8_t buf[1500];
    int64_t next_tick = 0;
    JNIEnv *env = NULL;
    if (g_jvm) {
        (*g_jvm)->AttachCurrentThread(g_jvm, &env, NULL);
    }

    while (!atomic_load(&g_stop)) {
        struct pollfd pf = { g_fd, POLLIN, 0 };
        poll(&pf, 1, 5);
        int64_t now = roam_plat_now_us();

        for (int k = 0; k < 256; k++) {
            struct sockaddr_in sa;
            socklen_t sl = sizeof sa;
            ssize_t n = recvfrom(g_fd, buf, sizeof buf, MSG_DONTWAIT, (struct sockaddr *)&sa, &sl);
            if (n < 0) break;
            if (sa.sin_family != AF_INET) continue;
            uint32_t ip = ntohl(sa.sin_addr.s_addr);
            uint16_t port = ntohs(sa.sin_port);

            roam_plat_lock();
            g_st.recv++;
            g_st.recv_bytes += (uint64_t)n;
            if (g_s) {
                if (n > RC_MAX_DGRAM) {
                    g_s->rx++;
                    g_s->rx_bad++;
                } else {
                    rc_receive(g_s, ip, port, buf, (int)n, now);
                }
            }
            roam_plat_unlock();
        }

        if (now >= next_tick) {
            roam_plat_lock();
            if (g_s) rc_tick(g_s, now);
            roam_plat_unlock();
            next_tick = now + 10000; // 10ms
        }
    }
    if (g_jvm && env) {
        (*g_jvm)->DetachCurrentThread(g_jvm);
    }
    return NULL;
}

int roam_plat_start(const roam_plat_cfg *cfg, rc_session *s) {
    roam_plat_lock();
    if (g_fd >= 0) {
        roam_plat_unlock();
        return 0;
    }
    g_s = s;
    if (cfg) g_cfg = *cfg;
    if (g_hub_ip) {
        s->conf.hub_ip = g_hub_ip;
        s->conf.hub_port = cfg && cfg->port ? cfg->port : 47210;
        s->conf.snap_states = 1;
        s->hub_hello_tx = INT64_MIN / 4;
        __android_log_print(ANDROID_LOG_INFO, "NFSU2-Roam", "Enabled Free Roam Hub: %08x:%u", g_hub_ip, s->conf.hub_port);
    }

    g_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (g_fd < 0) {
        __android_log_print(ANDROID_LOG_ERROR, "NFSU2-Roam", "Failed creating UDP socket: %s", strerror(errno));
        roam_plat_unlock();
        return -1;
    }

    int broadcast = 1;
    setsockopt(g_fd, SOL_SOCKET, SO_BROADCAST, &broadcast, sizeof broadcast);
    int reuse = 1;
    setsockopt(g_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof reuse);

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(cfg && cfg->port ? cfg->port : 47210);
    sa.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(g_fd, (struct sockaddr *)&sa, sizeof sa) < 0) {
        __android_log_print(ANDROID_LOG_WARN, "NFSU2-Roam", "Failed binding UDP 47210: %s", strerror(errno));
    }

    s->io.send = io_send;
    s->io.broadcast = io_broadcast;
    s->io.event = io_event;

    atomic_store(&g_stop, 0);
    g_thr_on = (pthread_create(&g_thr, NULL, net_thread, NULL) == 0);

    __android_log_print(ANDROID_LOG_INFO, "NFSU2-Roam", "Native Free Roam network started on UDP %u", ntohs(sa.sin_port));
    roam_plat_unlock();
    return 0;
}

void roam_plat_stop(uint8_t bye_reason) {
    (void)bye_reason;
    roam_plat_lock();
    if (g_fd < 0) {
        roam_plat_unlock();
        return;
    }
    atomic_store(&g_stop, 1);
    int fd = g_fd;
    g_fd = -1;
    close(fd);
    roam_plat_unlock();

    if (g_thr_on) {
        pthread_join(g_thr, NULL);
        g_thr_on = 0;
    }
    __android_log_print(ANDROID_LOG_INFO, "NFSU2-Roam", "Native Free Roam network stopped");
}

int roam_plat_parse_peers(const char *list, int test_mode, uint16_t defport, uint32_t *ip, uint16_t *port, int max) {
    (void)test_mode;
    if (!list || !*list || max <= 0) return 0;
    int count = 0;
    char copy[512];
    strncpy(copy, list, sizeof copy - 1);
    copy[sizeof copy - 1] = 0;

    char *token = strtok(copy, ",; ");
    while (token && count < max) {
        char *colon = strchr(token, ':');
        uint16_t p = defport;
        if (colon) {
            *colon = 0;
            p = (uint16_t)atoi(colon + 1);
        }
        struct in_addr addr;
        if (inet_pton(AF_INET, token, &addr) > 0) {
            ip[count] = ntohl(addr.s_addr);
            port[count] = p;
            count++;
        }
        token = strtok(NULL, ",; ");
    }
    return count;
}

/* Free Roam Engine Per-Frame Hook */
extern void roam_game_frame(CPU *c);

/* Weak dispatch_patch fallback if host engine does not export it */
__attribute__((weak)) void dispatch_patch(uint32_t a, void (*f)(CPU *)) {
    (void)a; (void)f;
}

#include "roam_patches.h"

static void framerate_pacing_fix(void) {
    if (g_p_mem_base && *g_p_mem_base) {
        static int64_t s_last_tick_us = 0;
        int64_t now_us = roam_plat_now_us();
        float real_elapsed = (s_last_tick_us > 0) ? (float)(now_us - s_last_tick_us) / 1000000.0f : 0.016666668f;
        s_last_tick_us = now_us;
        nfs_rust_apply_engine_pacing((uint8_t *)(*g_p_mem_base), real_elapsed);
    }
}

static volatile uint32_t s_target_fps = 0;

__attribute__((visibility("default"))) void nfs_roam_set_frame_limit(uint32_t fps) {
    s_target_fps = (fps >= 30 && fps <= 240) ? fps : 0;
}

static void pace_frame(void) {
    /* Pacing is handled cooperatively by host FramePacer in guest_runtime via yieldGuestMachine.
     * Avoid blocking nanosleep here which double-waits and starves guest background threads. */
}

static _Atomic uint32_t g_stick_x_bits = 0u;
static _Atomic uint32_t g_stick_y_bits = 0u;

static inline void roam_store_stick(float x, float y) {
    uint32_t xb, yb;
    memcpy(&xb, &x, sizeof(xb));
    memcpy(&yb, &y, sizeof(yb));
    atomic_store_explicit(&g_stick_x_bits, xb, memory_order_relaxed);
    atomic_store_explicit(&g_stick_y_bits, yb, memory_order_relaxed);
}

static inline void roam_load_stick(float *out_x, float *out_y) {
    uint32_t xb = atomic_load_explicit(&g_stick_x_bits, memory_order_relaxed);
    uint32_t yb = atomic_load_explicit(&g_stick_y_bits, memory_order_relaxed);
    memcpy(out_x, &xb, sizeof(*out_x));
    memcpy(out_y, &yb, sizeof(*out_y));
}

/* =========================================================================
 * ARM64 Runtime Inline Hooking & Right Stick Camera / Garage Viewer Engine
 * ========================================================================= */

typedef void (*recomp_void_func_t)(void);
typedef void (*recomp_hook_func_t)(uint32_t va);

static recomp_void_func_t s_orig_4a5d90 = NULL;
static recomp_void_func_t s_orig_5c7ec0 = NULL;
static recomp_void_func_t s_orig_5caad0 = NULL;
static recomp_void_func_t s_orig_4172d0 = NULL;
static recomp_void_func_t s_orig_5ff490 = NULL;
static recomp_void_func_t s_orig_492e10 = NULL;
static recomp_void_func_t s_orig_61ad80 = NULL;
static recomp_void_func_t s_orig_483b40 = NULL;
static recomp_void_func_t s_orig_54ee40 = NULL;
static recomp_void_func_t s_orig_49b960 = NULL;
static recomp_void_func_t s_orig_49b930 = NULL;
static recomp_void_func_t s_orig_4b6510 = NULL;
static recomp_void_func_t s_orig_49b8a0 = NULL;
static recomp_void_func_t s_orig_49b8e0 = NULL;
static recomp_void_func_t s_orig_600590 = NULL;
static recomp_hook_func_t s_orig_recomp_hook = NULL;

extern void roam_game_hud(void *c);
static void hook_sub_00600590(void) {
    if (s_orig_600590) {
        s_orig_600590();
    }
    roam_game_hud(NULL);
}

typedef uint32_t (*dispatch_d3d9_func_t)(uint32_t token, const uint32_t *args, uint32_t *argumentCount);
static dispatch_d3d9_func_t s_orig_dispatch_d3d9 = NULL;

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t refresh_num;
    uint32_t refresh_den;
    uint32_t bits_per_pixel;
    uint8_t  interlaced;
    uint8_t  pad[3];
} DxvkWsiMode;

typedef void (*configure_res_modes_fn)(void);
typedef int (*nfs_android_res_fn)(void);
typedef uint8_t (*wsi_get_display_mode_fn)(void *monitor, uint32_t mode_num, DxvkWsiMode *mode);
typedef void (*widescreen_init_fn)(const char *game_root);
typedef void (*widescreen_set_res_fn)(unsigned width, unsigned height);
typedef void (*widescreen_apply_fps_fn)(void);
typedef void (*set_guest_frame_limit_fn)(uint32_t fps);

static configure_res_modes_fn s_orig_configure_res_modes = NULL;
static nfs_android_res_fn s_orig_nfs_android_res = NULL;
static wsi_get_display_mode_fn s_orig_wsi_get_display_mode = NULL;
static widescreen_init_fn s_orig_widescreen_init = NULL;
static widescreen_set_res_fn s_orig_widescreen_set_res = NULL;
static widescreen_apply_fps_fn s_orig_widescreen_apply_fps = NULL;
static set_guest_frame_limit_fn s_fn_set_guest_frame_limit = NULL;

typedef struct {
    uint32_t w;
    uint32_t h;
    uint32_t pct;
} CustomResMode;

static CustomResMode s_custom_modes[6];
static uint32_t s_custom_mode_count = 0;
static uint32_t s_res_active_slot = 2;
static int s_custom_modes_ready = 0;
static int s_boot_selftest_pending = 0;
static uint32_t *s_p_guest_render_modes = NULL;
static uint8_t *s_p_first_game_res = NULL;

static recomp_void_func_t arm64_inline_hook(void *target_func, void *hook_func) {
    if (!target_func || !hook_func) return NULL;
    uint32_t *target = (uint32_t *)target_func;

    if (target[0] == 0x58000050u && target[1] == 0xd61f0200u) {
        __android_log_print(ANDROID_LOG_WARN, "NFSU2-Hook",
                            "Target %p already inline-hooked, skipping duplicate hook", target_func);
        return NULL;
    }

    static uint8_t *s_tramp_page = NULL;
    static size_t s_tramp_offset = 0;
    if (!s_tramp_page) {
        s_tramp_page = (uint8_t *)mmap(NULL, 65536, PROT_READ | PROT_WRITE | PROT_EXEC,
                                       MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
        if (s_tramp_page == MAP_FAILED) {
            s_tramp_page = NULL;
            __android_log_print(ANDROID_LOG_ERROR, "NFSU2-Hook", "mmap trampoline page failed");
            return NULL;
        }
    }
    if (s_tramp_offset + 64 > 65536) {
        __android_log_print(ANDROID_LOG_ERROR, "NFSU2-Hook", "trampoline page exhausted");
        return NULL;
    }

    uint8_t *tramp = s_tramp_page + s_tramp_offset;
    s_tramp_offset += 64;

    // 1. Copy first 4 instructions (16 bytes) and relocate any PC-relative ADRP via literal slots
    uint32_t *t_insns = (uint32_t *)tramp;
    size_t lit_idx = 0;
    for (size_t i = 0; i < 4; i++) {
        uint32_t insn = target[i];
        if ((insn & 0x9f000000u) == 0x90000000u && lit_idx < 4) {
            uint32_t rd = insn & 0x1fu;
            uint32_t immlo = (insn >> 29) & 0x3u;
            uint32_t immhi = (insn >> 5) & 0x7ffffu;
            int64_t imm21 = (int64_t)((immhi << 2) | immlo);
            if (imm21 & (1LL << 20)) imm21 -= (1LL << 21);
            uint64_t orig_pc = (uint64_t)((uintptr_t)&target[i]);
            uint64_t target_page = (orig_pc & ~0xfffULL) + (uint64_t)(imm21 << 12);
            uint64_t lit_addr = (uint64_t)((uintptr_t)(tramp + 32 + lit_idx * 8));
            *(uint64_t *)(tramp + 32 + lit_idx * 8) = target_page;
            uint64_t tramp_pc = (uint64_t)((uintptr_t)(tramp + i * 4));
            int64_t delta_words = ((int64_t)lit_addr - (int64_t)tramp_pc) >> 2;
            t_insns[i] = 0x58000000u | (((uint32_t)delta_words & 0x7ffffu) << 5) | rd;
            lit_idx++;
        } else {
            t_insns[i] = insn;
        }
    }

    // 2. Append branch to target + 16 (4 instructions)
    uint32_t *t_code = (uint32_t *)(tramp + 16);
    t_code[0] = 0x58000050; // ldr x16, [pc, #8]
    t_code[1] = 0xd61f0200; // br x16
    *(uint64_t *)(tramp + 24) = (uint64_t)((uintptr_t)target + 16);

    __builtin___clear_cache((char *)tramp, (char *)tramp + 64);

    // 3. Make target code page writable
    long page_sz = sysconf(_SC_PAGESIZE);
    if (page_sz <= 0) page_sz = 16384;
    uintptr_t page_start = (uintptr_t)target & ~((uintptr_t)page_sz - 1);
    if (mprotect((void *)page_start, page_sz * 2, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        __android_log_print(ANDROID_LOG_ERROR, "NFSU2-Hook", "mprotect failed for target %p", target);
        return NULL;
    }

    // 4. Overwrite target with jump to hook_func
    target[0] = 0x58000050; // ldr x16, [pc, #8]
    target[1] = 0xd61f0200; // br x16
    *(uint64_t *)(&target[2]) = (uint64_t)((uintptr_t)hook_func);

    __builtin___clear_cache((char *)target, (char *)target + 16);

    return (recomp_void_func_t)tramp;
}

#define VW_TURN      0x248u        /* float: the viewer's turn speed (60 deg/sec at 1.0) */
#define VW_TILT      0x24cu        /* float: its camera's tilt speed */
#define VW_ANGLE     0x274u        /* float: the car's angle, degrees */
#define G_FE_BUSY    0x00838578u   /* the front end takes no input now */
#define G_MOUSE_MID  0x008763f7u   /* byte: the mouse's middle button is down */
#define G_SHOWCASE   0x008363fcu   /* byte: the showcase turns the car */
#define G_VIEW_IDLE  0x00837aa0u   /* when the viewer was last turned */
#define G_REALTIMER  0x008651acu

static void hook_sub_004a5d90(void) {
    static uint32_t turning = 0;
    uint32_t v = (g_p_ecx && g_p_mem_base && *g_p_mem_base) ? *g_p_ecx : 0;

    if (s_orig_4a5d90) {
        s_orig_4a5d90();
    }

    if (!g_p_mem_base || !*g_p_mem_base || !v) return;
    if (!rh_mem_committed(v, 0x280)) return;

    static void (*s_garage_apply)(uint32_t, void *) = NULL;
    if (!s_garage_apply) {
        void *h = dlopen("libgame_core.so", RTLD_NOLOAD);
        if (!h) h = dlopen("libgame_core.so", RTLD_NOW | RTLD_GLOBAL);
        if (h) s_garage_apply = (void (*)(uint32_t, void *))dlsym(h, "nfs_garage_apply_viewer");
        if (!s_garage_apply) s_garage_apply = (void (*)(uint32_t, void *))dlsym(RTLD_DEFAULT, "nfs_garage_apply_viewer");
    }
    if (s_garage_apply) {
        s_garage_apply(v, (void *)(*g_p_mem_base));
        return;
    }

    if (rh_mem_committed(G_MOUSE_MID, 1) && MR8(G_MOUSE_MID)) {
        turning = 0;
        return;
    }

    float x = 0.f;
    float y = 0.f;
    roam_load_stick(&x, &y);
    float r = sqrtf(x * x + y * y);
    if (r < 0.15f) {
        x = 0.f;
        y = 0.f;
    }

    int busy = (rh_mem_committed(G_FE_BUSY, 4) && MR32(G_FE_BUSY) != 0);

    if (x == 0.f && y == 0.f) {
        if (turning == v) {
            MRF32(v + VW_TURN) = 0.f;
            MRF32(v + VW_TILT) = 0.f;
        }
        turning = 0;
        return;
    }

    MRF32(v + VW_TURN) = x;
    MRF32(v + VW_TILT) = y;
    if (rh_mem_committed(G_SHOWCASE, 1)) {
        MR8(G_SHOWCASE) = 0;
    }
    if (rh_mem_committed(G_VIEW_IDLE, 4) && rh_mem_committed(G_REALTIMER, 4)) {
        MR32(G_VIEW_IDLE) = MR32(G_REALTIMER);
    }
    turning = v;
}

#define CAR_POS      0x60u         /* the car's centre, world */
#define CAM_POS      0x40u         /* the camera's eye, world */
#define CAM_FWD      0x50u         /* its forward */
#define CAM_TARGET   0x60u         /* the point it looks at */
#define CAM_TURNED   0x70u         /* its bytes the turn changes: the matrix, those three */
#define NCAM         2

#define STICK_ON     0.20f
#define STICK_FULL   0.85f
#define TAU_S        0.1385f
#define BACK_RAD     2.4f
#define SNAP_IN      0.44f
#define SNAP_OUT     0.61f
#define SNAP_R       0.50f
#define SNAP_R_OFF   0.40f
#define IN_CAR_M     3.0f
#define REST_RAD     0.0005f
#define PI_F         3.14159265358979323846f

static float    s_look_yaw = 0.f;
static int      s_look_back = 0;
static double   s_look_last_t = 0.0;
static int      s_look_active = 0;
static float    s_pivot_x = 0.f, s_pivot_y = 0.f;
static uint32_t s_turned_cams[NCAM] = {0};
static uint8_t  s_keep_cam[NCAM][CAM_TURNED];
static uint8_t  s_made_cam[NCAM][CAM_TURNED];
static int      s_num_cams_turned = 0;

static uint32_t get_driving_car(void) {
    if (!g_p_mem_base || !*g_p_mem_base) return 0;
    if (!rh_mem_committed(0x008654a4u, 4) || MR32(0x008654a4u) != 6u) return 0;
    if (!rh_mem_committed(0x008900ac, 4)) return 0; // SPLIT_PLAYERS_INDEX
    uint32_t pl = MR32(0x008900ac);
    if (!pl || pl >= 0x7fffffff || !rh_mem_committed(pl + 4, 4)) return 0;
    uint32_t car = MR32(pl + 4);
    if (!car || car >= 0x7fffffff || !rh_mem_committed(car + CAR_POS, 16)) return 0;

    // Check mover type (pl + 0x238 is mover; mover + 0xc is type, 1 = MOVER_DRIVE)
    if (rh_mem_committed(pl + 0x238, 4)) {
        uint32_t mv = MR32(pl + 0x238);
        if (mv && mv < 0x7fffffff && rh_mem_committed(mv + 0x0c, 4)) {
            uint32_t mv_type = MR32(mv + 0x0c);
            if (mv_type != 1) return 0;
        }
    }
    return car;
}

static float get_car_speed_mps(uint32_t car) {
    if (!car || !rh_mem_committed(car + 0x430, 4)) return 0.0f;
    float spd = MRF32(car + 0x430);
    if (spd >= 0.0f && spd < 200.0f) return spd;
    if (rh_mem_committed(car + 0x70, 12)) {
        float vx = MRF32(car + 0x70), vy = MRF32(car + 0x74), vz = MRF32(car + 0x78);
        float len = sqrtf(vx * vx + vy * vy + vz * vz);
        if (len >= 0.0f && len < 200.0f) return len;
    }
    return 0.0f;
}

static float compute_stick_yaw(int can, int *back) {
    *back = 0;
    if (!can) return 0.f;
    float x = 0.f, y = 0.f;
    roam_load_stick(&x, &y);
    float r = hypotf(x, y);
    if (r < STICK_ON) return 0.f;

    float off = PI_F - fabsf(atan2f(x, -y));
    if (s_look_back ? (off < SNAP_OUT && r > SNAP_R_OFF) : (off < SNAP_IN && r > SNAP_R)) {
        *back = 1;
        return 0.f;
    }
    if (off < (s_look_back ? SNAP_OUT : SNAP_IN)) return 0.f;

    float k = fminf(1.f, (r - STICK_ON) / (STICK_FULL - STICK_ON));
    float dir = atan2f(x, -y);
    int side = (fabsf(s_look_yaw) > 0.05f) ? (s_look_yaw > 0.f ? 1 : -1) : (x >= 0.f ? 1 : -1);
    if (fabsf(dir) > BACK_RAD && (dir > 0.f ? 1 : -1) != side) {
        dir += side * 2.f * PI_F;
    }
    return dir * k;
}

static void turn_cam_xy(float *p, int pt) {
    float c = cosf(s_look_yaw), s = sinf(s_look_yaw);
    float ox = pt ? s_pivot_x : 0.f, oy = pt ? s_pivot_y : 0.f;
    float x = p[0] - ox, y = p[1] - oy;
    p[0] = ox + x * c + y * s;
    p[1] = oy - x * s + y * c;
}

static void turn_cam_matrix(uint32_t cam) {
    float c = cosf(s_look_yaw), s = -sinf(s_look_yaw);
    float *M = (float *)GPTR(cam);
    float tx = s_pivot_x - (s_pivot_x * c + s_pivot_y * s);
    float ty = s_pivot_y - (-s_pivot_x * s + s_pivot_y * c);
    float r0[4], r1[4];
    for (int k = 0; k < 4; k++) {
        r0[k] = c * M[k] - s * M[4 + k];
        r1[k] = s * M[k] + c * M[4 + k];
    }
    for (int k = 0; k < 4; k++) {
        M[12 + k] += tx * M[k] + ty * M[4 + k];
        M[k] = r0[k];
        M[4 + k] = r1[k];
    }
}

static void restore_turned_cameras(void) {
    for (int i = 0; i < s_num_cams_turned; i++) {
        uint32_t cam = s_turned_cams[i];
        if (cam && rh_mem_committed(cam, CAM_TURNED)) {
            if (memcmp(GPTR(cam), s_made_cam[i], CAM_TURNED) == 0) {
                memcpy(GPTR(cam), s_keep_cam[i], CAM_TURNED);
            }
        }
    }
    s_num_cams_turned = 0;
}

static void turn_one_camera(uint32_t cam) {
    if (!cam || !rh_mem_committed(cam, CAM_TURNED) || s_num_cams_turned >= NCAM) return;
    for (int i = 0; i < s_num_cams_turned; i++) {
        if (s_turned_cams[i] == cam) return;
    }
    memcpy(s_keep_cam[s_num_cams_turned], GPTR(cam), CAM_TURNED);
    turn_cam_matrix(cam);
    turn_cam_xy((float *)GPTR(cam + CAM_POS), 1);
    turn_cam_xy((float *)GPTR(cam + CAM_FWD), 0);
    turn_cam_xy((float *)GPTR(cam + CAM_TARGET), 1);
    memcpy(s_made_cam[s_num_cams_turned], GPTR(cam), CAM_TURNED);
    s_turned_cams[s_num_cams_turned++] = cam;
}

static void look_process_view(uint32_t view_id, uint32_t cam) {
    if (view_id != 1u) {
        if (s_look_active && cam) turn_one_camera(cam);
        return;
    }

    restore_turned_cameras();

    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    double t = ts.tv_sec + ts.tv_nsec * 1e-9;
    float dt = (s_look_last_t > 0.0) ? (float)(t - s_look_last_t) : 0.016f;
    s_look_last_t = t;
    if (dt > 0.25f) dt = 0.25f;

    uint32_t car = get_driving_car();
    int back = 0;
    float want = compute_stick_yaw(car != 0, &back);

    if (back) {
        if (!s_look_back) s_look_yaw = (s_look_yaw < -0.05f) ? -PI_F : PI_F;
        s_look_back = 1;
        s_look_active = 1;
    } else {
        if (s_look_back) {
            s_look_back = 0;
            if (want == 0.f) s_look_yaw = 0.f;
        }
        float d = want - s_look_yaw;
        while (d > PI_F) d -= 2.f * PI_F;
        while (d < -PI_F) d += 2.f * PI_F;
        s_look_yaw += d * (1.f - expf(-dt / TAU_S));
        while (s_look_yaw > PI_F) s_look_yaw -= 2.f * PI_F;
        while (s_look_yaw < -PI_F) s_look_yaw += 2.f * PI_F;
    }

    if (!car || (want == 0.f && !s_look_back && fabsf(s_look_yaw) < REST_RAD)) {
        s_look_yaw = 0.f;
        s_look_active = 0;
        return;
    }

    float cx = MRF32(car + CAR_POS), cy = MRF32(car + CAR_POS + 4u);
    if (cam && rh_mem_committed(cam + CAM_POS, 12)) {
        float ex = MRF32(cam + CAM_POS), ey = MRF32(cam + CAM_POS + 4u);
        if (hypotf(ex - cx, ey - cy) < IN_CAR_M) {
            cx = ex;
            cy = ey;
        }
    }
    s_pivot_x = cx;
    s_pivot_y = cy;
    s_look_active = 1;
    turn_one_camera(cam);
}

static float get_configured_draw_distance(void) {
    const char *dd = getenv("NFSU2_DRAW_DISTANCE");
    if (dd && *dd) {
        float val = strtof(dd, NULL);
        if (val > 0.0f) return val;
    }
    return 0.0f;
}

static void hook_sub_005c7ec0(void) {
    uint32_t view_id = 0;
    uint32_t cam = 0;
    float max_far = 0.0f;
    float dd = get_configured_draw_distance();
    if (g_p_mem_base && *g_p_mem_base && g_p_esp && *g_p_esp) {
        uint32_t esp = *g_p_esp;
        if (rh_mem_committed(esp + 4, 4)) {
            uint32_t view = MR32(esp + 4);
            if (view && rh_mem_committed(view + 4, 0x40)) {
                view_id = MR32(view + 4);
                cam = MR32(view + 0x40);
                if (view_id == 1u || view_id == 4u) {
                    int replay_on = (rh_mem_committed(0x008650d0u, 4) && MR32(0x008650d0u) != 0u);
                    if (!replay_on) {
                        look_process_view(view_id, cam);
                    }
                }
                if (dd >= 30.0f && (view_id >= 1u && view_id <= 5u)) {
                    max_far = (view_id == 4u) ? 70.0f : ((view_id == 3u) ? (dd * 0.75f) : dd);
                    if (view_id == 3u && max_far < 35.0f) max_far = 35.0f;
                    if (cam && rh_mem_committed(cam + 0xC0u, 4)) {
                        if (MRF32(cam + 0xC0u) > max_far) {
                            MRF32(cam + 0xC0u) = max_far;
                        }
                    }
                }
            }
        }
    }

    if (s_orig_5c7ec0) {
        s_orig_5c7ec0();
    }

    if (max_far >= 30.0f && cam && rh_mem_committed(cam + 0xC0u, 4)) {
        if (MRF32(cam + 0xC0u) > max_far) {
            MRF32(cam + 0xC0u) = max_far;
        }
    }

    if (view_id == 1u && g_p_mem_base && *g_p_mem_base) {
        static uint32_t s_last_pacing_fc = 0;
        uint32_t fc = rh_mem_committed(0x00870818u, 4) ? MR32(0x00870818u) : 0;
        if (fc != s_last_pacing_fc) {
            s_last_pacing_fc = fc;
            if (!s_orig_dispatch_d3d9) g_frame_count++;
            sndlead_frame_tick();
            if (rh_mem_committed(0x00870cc4u, 4) && MR32(0x00870cc4u) > 1u) {
                MR32(0x00870cc4u) = 1u;
            }
            if (rh_mem_committed(0x007fb700u, 4)) MR32(0x007fb700u) = 1u;
            if (rh_mem_committed(0x007fb714u, 4)) MRF32(0x007fb714u) = 3.0f;
        }
    }
}

static void hook_sub_005caad0(void) {
    static int s_gc_checked = 0;
    static void *s_h_gc = NULL;
    static void (*s_fn_bypass)(int) = NULL;

    if (!s_gc_checked) {
        s_gc_checked = 1;
        s_h_gc = dlopen("libgraphics_cache.so", RTLD_NOLOAD | RTLD_GLOBAL);
        if (!s_h_gc) s_h_gc = dlopen("libgraphics_cache.so", RTLD_LAZY | RTLD_GLOBAL);
        if (s_h_gc) {
            s_fn_bypass = (void (*)(int))dlsym(s_h_gc, "nfs_camera_cull_set_bypass");
        }
    }

    if (s_fn_bypass) s_fn_bypass(1);

    if (g_p_mem_base && *g_p_mem_base) {
        uint32_t view4 = 0x00832DE0u + 4u * 0x70u; // 0x00832FA0
        if (rh_mem_committed(view4 + 0x40u, 4)) {
            uint32_t cam4 = MR32(view4 + 0x40u);
            if (cam4 >= 0x10000u && rh_mem_committed(cam4 + 0xC0u, 4)) {
                // Bound road reflection camera FarZ to 70m max.
                // Setting 10,000m causes the entire city geometry to be drawn twice
                // on wet/puddle world sections, overflowing Mali Valhall TBDR tile buffers.
                float refl_far = 70.0f;
                if (MRF32(cam4 + 0xC0u) > refl_far || MRF32(cam4 + 0xC0u) < 10.0f) {
                    MRF32(cam4 + 0xC0u) = refl_far;
                }
            }
        }
    }

    if (s_orig_5caad0) {
        s_orig_5caad0();
    }

    if (s_fn_bypass) s_fn_bypass(0);
}

/* =========================================================================
 * GameCore Enhancements (nfsu2-web parity: HFR, AI Catchup, Audio & Particles)
 * ========================================================================= */

#define G_CAREER        0x00863470u
#define CAREER_RACE     0x8730u
#define DRV_PACE        0x770u            /* AI driver: M, the target speed's factor */
#define DRV_VEHICLE     0x4u
#define VEH_BOOST       0x468u            /* vehicle: max(M, 1), power and grip */

static void catchup_apply(uint32_t drv) {
    if (!rh_mem_committed(G_CAREER + CAREER_RACE, 4) || !MR32(G_CAREER + CAREER_RACE)) return;
    if (!drv || !rh_mem_committed(drv + DRV_PACE, 4) || !rh_mem_committed(drv + DRV_VEHICLE, 4)) return;
    uint32_t veh = MR32(drv + DRV_VEHICLE);
    int car = (veh && rh_mem_committed(veh + VEH_BOOST, 4));
    float m = MRF32(drv + DRV_PACE);
    float b = car ? MRF32(veh + VEH_BOOST) : 1.0f;
    // Normalize catchup: clamp AI pace factor and vehicle boost factor to 1.0 max
    // prevents artificial rocket speed spikes when AI is behind player
    if (m > 1.0f) {
        MRF32(drv + DRV_PACE) = 1.0f;
    }
    if (car && b > 1.0f) {
        MRF32(veh + VEH_BOOST) = 1.0f;
    }
}

static void hook_sub_004172d0(void) {
    uint32_t drv = (g_p_ecx && g_p_mem_base && *g_p_mem_base) ? *g_p_ecx : 0;
    if (s_orig_4172d0) {
        s_orig_4172d0();
    }
    if (drv) {
        catchup_apply(drv);
    }
}

#define A_CAP 0x007a572cu
static void hook_sub_005ff490(void) {
    float cap = (rh_mem_committed(A_CAP, 4)) ? MRF32(A_CAP) : 0.0f;
    if (s_orig_5ff490) {
        s_orig_5ff490();
    }
    // Restore frame rate cap request to prevent network/career races from locking to 30 FPS
    if (rh_mem_committed(A_CAP, 4)) {
        MRF32(A_CAP) = cap;
    }
}

#define A_REALDT 0x00865198u
static void hook_sub_00492e10(void) {
    uint32_t esp = (g_p_esp && g_p_mem_base && *g_p_mem_base) ? *g_p_esp : 0;
    uint32_t ecx = (g_p_ecx) ? *g_p_ecx : 0;
    if (esp >= 0x10000u && rh_mem_committed(esp, 8) && ecx == 0x00835860u) {
        if (MR32(esp) == 0x005d2c1cu) {
            float k = MRF32(esp + 4u);
            if (rh_mem_committed(A_REALDT, 4)) {
                float dt = MRF32(A_REALDT);
                if (dt > 0.0f && dt < k) {
                    MRF32(esp + 4u) = dt;
                }
            }
        }
    }
    if (s_orig_492e10) {
        s_orig_492e10();
    }
}

#define A_FRAMECNT   0x00870818u
#define A_STREAK_FC  0x008a44ecu
#define G_WORLD      0x008a4454u
#define TR_CARS 16
#define TR_HIST 24
#define TR_GAP  0.1

typedef struct {
    uint32_t ring;
    int n, head;
    double t[TR_HIST];
    uint8_t m[TR_HIST][64];
    uint8_t p[TR_HIST][16];
} TrailHist;

static TrailHist g_tr[TR_CARS];
static double g_tr_time = 0.0;

static TrailHist *trail_of(uint32_t ring) {
    int free_i = -1;
    for (int i = 0; i < TR_CARS; i++) {
        if (g_tr[i].ring == ring) return &g_tr[i];
        if (!g_tr[i].ring && free_i < 0) free_i = i;
    }
    if (free_i < 0) free_i = (int)(ring >> 4) % TR_CARS;
    memset(&g_tr[free_i], 0, sizeof(g_tr[free_i]));
    g_tr[free_i].ring = ring;
    return &g_tr[free_i];
}

static int trail_pick(const TrailHist *h, double t) {
    for (int k = 0; k < h->n; k++) {
        int i = (h->head - k + TR_HIST) % TR_HIST;
        if (h->t[i] <= t + 1e-4) return i;
    }
    return -1;
}

static void hook_sub_0061ad80(void) {
    if (!rh_mem_committed(A_FRAMECNT, 4) || !rh_mem_committed(A_STREAK_FC, 4) || !rh_mem_committed(G_WORLD, 4)) {
        if (s_orig_61ad80) s_orig_61ad80();
        return;
    }
    if (MR32(A_FRAMECNT) == MR32(A_STREAK_FC)) {
        if (s_orig_61ad80) s_orig_61ad80();
        return;
    }
    float dt = rh_mem_committed(A_REALDT, 4) ? MRF32(A_REALDT) : 0.0166667f;
    g_tr_time += (dt > 0.0f && dt < 0.25f) ? dt : 0.0;
    uint32_t rings[TR_CARS];
    int idx0[TR_CARS], nc = 0;
    uint32_t head = MR32(G_WORLD);
    if (head && rh_mem_committed(head, 4)) {
        for (uint32_t e = MR32(head); e && e != head && nc < TR_CARS && rh_mem_committed(e + 0x554, 4); e = MR32(e)) {
            uint32_t r = MR32(e + 0x554);
            if (!r || !rh_mem_committed(r + 0x2180, 4)) continue;
            rings[nc] = r;
            idx0[nc] = (int)MR32(r + 0x2180);
            nc++;
        }
    }
    if (s_orig_61ad80) {
        s_orig_61ad80();
    }
    double back = 1.0 / 60.0;
    for (int i = 0; i < nc; i++) {
        uint32_t r = rings[i];
        if (!rh_mem_committed(r + 0x2180, 4)) continue;
        int idx = (int)MR32(r + 0x2180);
        if (idx == idx0[i] || idx < 0 || idx > 2) continue;
        TrailHist *h = trail_of(r);
        if (h->n && (g_tr_time - h->t[h->head] > TR_GAP)) h->n = 0;
        h->head = (h->head + 1) % TR_HIST;
        if (h->n < TR_HIST) h->n++;
        h->t[h->head] = g_tr_time;
        if (rh_mem_committed(r + 0x2090 + (uint32_t)idx * 64u, 64)) {
            memcpy(h->m[h->head], (void *)GPTR(r + 0x2090 + (uint32_t)idx * 64u), 64);
        }
        if (rh_mem_committed(r + 0x2150 + (uint32_t)idx * 16u, 16)) {
            memcpy(h->p[h->head], (void *)GPTR(r + 0x2150 + (uint32_t)idx * 16u), 16);
        }
        int prev = (idx + 2) % 3, old = (idx + 1) % 3;
        int a = trail_pick(h, g_tr_time - back);
        if (a < 0) continue;
        int b = trail_pick(h, h->t[a] - back);
        if (rh_mem_committed(r + 0x2090 + (uint32_t)prev * 64u, 64)) {
            memcpy((void *)GPTR(r + 0x2090 + (uint32_t)prev * 64u), h->m[a], 64);
        }
        if (rh_mem_committed(r + 0x2150 + (uint32_t)prev * 16u, 16)) {
            memcpy((void *)GPTR(r + 0x2150 + (uint32_t)prev * 16u), h->p[a], 16);
        }
        if (b >= 0) {
            if (rh_mem_committed(r + 0x2090 + (uint32_t)old * 64u, 64)) {
                memcpy((void *)GPTR(r + 0x2090 + (uint32_t)old * 64u), h->m[b], 64);
            }
            if (rh_mem_committed(r + 0x2150 + (uint32_t)old * 16u, 16)) {
                memcpy((void *)GPTR(r + 0x2150 + (uint32_t)old * 16u), h->p[b], 16);
            }
        }
    }
}

#define A_SND_ON     0x00787a74u
#define A_SND_PAUSE  0x00787a78u
static uint32_t g_au_this = 0;
static double   g_au_carry = 0.0;

static void hook_sub_00483b40(void) {
    uint32_t self = (g_p_ecx) ? *g_p_ecx : 0;
    uint32_t esp = (g_p_esp && g_p_mem_base && *g_p_mem_base) ? *g_p_esp : 0;
    float dt = (esp >= 0x10000u && rh_mem_committed(esp + 4u, 4)) ? MRF32(esp + 4u) : 0.0f;
    if (self != g_au_this) {
        g_au_this = self;
        g_au_carry = 0.0;
    }
    int ok = self && rh_mem_committed(self + 0xa7, 1) &&
             rh_mem_committed(A_SND_ON, 4) && MR32(A_SND_ON) &&
             rh_mem_committed(A_SND_PAUSE, 4) && !MR32(A_SND_PAUSE);
    if (!ok || dt <= 0.0f) {
        if (dt > 0.0f) g_au_carry = 0.0;
        if (s_orig_483b40) s_orig_483b40();
        return;
    }
    int active = rh_mem_committed(self + 0x13, 1) ? !MR8(self + 0x13) : 1;
    uint32_t stamp = rh_mem_committed(self + 0xa4, 4) ? MR32(self + 0xa4) : 0;
    double d2 = dt;
    if (active) {
        d2 = (double)dt + g_au_carry;
        if (d2 > 0.25) d2 = 0.25;
        MRF32(esp + 4u) = (float)d2;
    }
    if (s_orig_483b40) {
        s_orig_483b40();
    }
    if (rh_mem_committed(self + 0xa4, 4) && MR32(self + 0xa4) != stamp) {
        g_au_carry = 0.0;
    } else {
        g_au_carry = active ? d2 : 0.0;
    }
}

#define A_FE_SPIN     0x007a667cu
static void fe_spinners_tick(void) {
    if (!rh_mem_committed(A_FE_SPIN, 4) || !rh_mem_committed(A_REALDT, 4)) return;
    static float s_van_spin = -1.0f;
    if (s_van_spin < 0.0f) s_van_spin = MRF32(A_FE_SPIN);
    float dt = MRF32(A_REALDT);
    if (dt > 0.0f && dt < 0.25f) {
        MRF32(A_FE_SPIN) = s_van_spin * 60.0f * dt;
    } else {
        MRF32(A_FE_SPIN) = s_van_spin;
    }
}

static void hook_recomp_hook(uint32_t va) {
    if (va == 0x005C7F64u) { // FixFOV (FOV_SCALE)
        uint32_t ebp = (g_p_ebp) ? *g_p_ebp : 0;
        uint32_t ecx = (g_p_ecx) ? *g_p_ecx : 0;
        uint32_t view = (ebp >= 0x10000u && ebp <= 0x7FFFF000u && rh_mem_committed(ebp + 4u, 4)) ? MR32(ebp + 4u) : ecx;
        if (view == 0) view = ecx;

        if (s_orig_recomp_hook) {
            s_orig_recomp_hook(va);
        }

        float dd = get_configured_draw_distance();
        if (dd >= 30.0f && (view >= 1u && view <= 5u)) {
            float max_far = (view == 4u) ? 70.0f : ((view == 3u) ? (dd * 0.75f) : dd);
            if (view == 3u && max_far < 35.0f) max_far = 35.0f;
            uint32_t esp = (g_p_esp && *g_p_esp) ? *g_p_esp : 0;
            if (esp >= 0x10000u && rh_mem_committed(esp + 0x0Cu, 4)) {
                if (MRF32(esp + 0x0Cu) > max_far) {
                    MRF32(esp + 0x0Cu) = max_far;
                }
            }
            uint32_t cam = (ebp >= 0x10000u && ebp <= 0x7FFFF000u && rh_mem_committed(ebp + 0x40u, 4)) ? MR32(ebp + 0x40u) : 0;
            if (cam >= 0x10000u && rh_mem_committed(cam + 0xC0u, 4)) {
                if (MRF32(cam + 0xC0u) > max_far) {
                    MRF32(cam + 0xC0u) = max_far;
                }
            }
        }
        return;
    }

    if (va == 0x005D2C12u) { /* FRAME_TIME (eDisplayFrame particle step) */
        if (s_orig_recomp_hook) {
            s_orig_recomp_hook(va);
        }
        if (g_p_mem_base && *g_p_mem_base && g_p_esp && *g_p_esp >= 0x10000u &&
            rh_mem_committed(A_REALDT, 4) && rh_mem_committed(*g_p_esp, 4)) {
            float rdt = MRF32(A_REALDT);
            if (rdt > 0.0f && rdt <= 0.25f) {
                if (rdt < (1.0f / 240.0f)) rdt = 1.0f / 240.0f;
                MRF32(*g_p_esp) = rdt;
            }
        }
        return;
    }

    if (s_orig_recomp_hook) {
        s_orig_recomp_hook(va);
    }
}

static void look_camera_frame_tick(void) {
    restore_turned_cameras();
}

typedef struct {
    int fps_limit;           /* 30, 60, 90, 120, 0(Uncapped) */
    int dxvk_invariant_pos;  /* 1=Safe(True), 0=Fast(False) */
    int boot_invariant_pos;
    int loaded;
} AdvOptionsState;

static AdvOptionsState s_adv_cfg = { 60, 1, 1, 0 };

static void adv_options_cfg_path(char *out, size_t out_sz) {
    const char *dir = getenv("NFSU2_DATA_DIR");
    if (!dir || !*dir) dir = "/sdcard/nfsu2";
    snprintf(out, out_sz, "%s/extra_settings.cfg", dir);
}

static void adv_options_load(void) {
    if (s_adv_cfg.loaded) return;
    s_adv_cfg.loaded = 1;

    const char *env_fps = getenv("NFSU2_FPS");
    if (env_fps && *env_fps) {
        int f = atoi(env_fps);
        if (f == 0 || f == 30 || f == 60 || f == 90 || f == 120) {
            s_adv_cfg.fps_limit = f;
        }
    } else if (s_target_fps > 0) {
        s_adv_cfg.fps_limit = (int)s_target_fps;
    }

    char path[512];
    adv_options_cfg_path(path, sizeof(path));
    FILE *fp = fopen(path, "r");
    if (!fp) {
        s_adv_cfg.boot_invariant_pos = s_adv_cfg.dxvk_invariant_pos;
        return;
    }

    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        const char *k = line;
        while (*k == ' ' || *k == '\t') k++;
        const char *v = eq + 1;
        while (*v == ' ' || *v == '\t') v++;
        int iv = atoi(v);
        if (strncmp(k, "invariant_position", 18) == 0) {
            s_adv_cfg.dxvk_invariant_pos = iv ? 1 : 0;
        }
    }
    fclose(fp);
    s_adv_cfg.boot_invariant_pos = s_adv_cfg.dxvk_invariant_pos;
}

static void adv_update_dxvk_conf_file(const char *conf_path, int invariant_pos) {
    if (!conf_path || !*conf_path) return;
    FILE *fp = fopen(conf_path, "r");
    if (!fp) return;

    char buf[8192];
    size_t out_len = 0;
    int replaced = 0;
    char line[256];
    while (fgets(line, sizeof(line), fp) && out_len + 260 < sizeof(buf)) {
        if (strncmp(line, "d3d9.invariantPosition", 22) == 0) {
            int n = snprintf(buf + out_len, sizeof(buf) - out_len,
                "d3d9.invariantPosition = %s\n", invariant_pos ? "True" : "False");
            if (n > 0) out_len += (size_t)n;
            replaced = 1;
        } else {
            size_t len = strlen(line);
            memcpy(buf + out_len, line, len);
            out_len += len;
        }
    }
    fclose(fp);

    if (!replaced && out_len + 48 < sizeof(buf)) {
        int n = snprintf(buf + out_len, sizeof(buf) - out_len,
            "d3d9.invariantPosition = %s\n", invariant_pos ? "True" : "False");
        if (n > 0) out_len += (size_t)n;
    }

    FILE *wf = fopen(conf_path, "w");
    if (wf) {
        fwrite(buf, 1, out_len, wf);
        fclose(wf);
    }
}

static void adv_options_save(void) {
    char path[512];
    adv_options_cfg_path(path, sizeof(path));
    FILE *fp = fopen(path, "w");
    if (fp) {
        fprintf(fp, "invariant_position=%d\n", s_adv_cfg.dxvk_invariant_pos);
        fclose(fp);
    }

    const char *dxvk_env = getenv("DXVK_CONFIG_FILE");
    if (dxvk_env && *dxvk_env) {
        adv_update_dxvk_conf_file(dxvk_env, s_adv_cfg.dxvk_invariant_pos);
    }
    const char *dir = getenv("NFSU2_DATA_DIR");
    if (!dir || !*dir) dir = "/sdcard/nfsu2";
    char dxvk_game[512];
    snprintf(dxvk_game, sizeof(dxvk_game), "%s/dxvk.conf", dir);
    adv_update_dxvk_conf_file(dxvk_game, s_adv_cfg.dxvk_invariant_pos);
}

static void adv_apply_fps_limit(int fps) {
    s_adv_cfg.fps_limit = fps;
    char fps_buf[16];
    snprintf(fps_buf, sizeof(fps_buf), "%d", fps);
    setenv("NFSU2_FPS", fps_buf, 1);
    nfs_roam_set_frame_limit((uint32_t)fps);
    if (!s_fn_set_guest_frame_limit) {
        void *h_main = dlopen("libnfsu2_android.so", RTLD_NOLOAD | RTLD_GLOBAL);
        s_fn_set_guest_frame_limit = (set_guest_frame_limit_fn)dlsym(
            h_main ? h_main : RTLD_DEFAULT, "_Z18setGuestFrameLimitj");
    }
    if (s_fn_set_guest_frame_limit) {
        s_fn_set_guest_frame_limit((uint32_t)fps);
    }
}

#define D3D9_REF_BUCKETS 128u
#define D3D9_REF_WAYS    8u
#define D3D9_REF_SLOTS   (D3D9_REF_BUCKETS * D3D9_REF_WAYS)

typedef struct {
    uint32_t handle;
    uint32_t token_addref;
    uint32_t base_refs;   /* 0 = pinned non-foldable (e.g. texture owns child surfaces) */
    uint32_t extra_refs;
    uint8_t  kind;
} D3D9RefEntry;

typedef struct {
    uint32_t device_handle;
    uint8_t  in_state_block;
    uint8_t  any_dirty;
    uint64_t epoch;
    uint32_t rs[256];
    uint8_t  rs_valid[256];
    uint32_t rs_pend[256];
    uint64_t rs_dirty[4];
    uint32_t token_rs;
    uint32_t ss[16][16];
    uint8_t  ss_valid[16][16];
    uint32_t ss_pend[16][16];
    uint16_t ss_dirty[16];
    uint32_t ss_dirty_mask;
    uint32_t token_ss;
    uint32_t tss[8][33];
    uint8_t  tss_valid[8][33];
    uint32_t tss_pend[8][33];
    uint64_t tss_dirty[8];
    uint32_t tss_dirty_mask;
    uint32_t token_tss;
    uint32_t tex[16];
    uint64_t tex_epoch[16];
    uint8_t  tex_valid[16];
    uint32_t decl;
    uint64_t decl_epoch;
    uint8_t  decl_valid;
    uint32_t fvf;
    uint8_t  fvf_valid;
    uint32_t vs;
    uint64_t vs_epoch;
    uint8_t  vs_valid;
    uint32_t ps;
    uint64_t ps_epoch;
    uint8_t  ps_valid;
    uint32_t stream_buf[4];
    uint32_t stream_off[4];
    uint32_t stream_stride[4];
    uint64_t stream_epoch[4];
    uint8_t  stream_valid[4];
    uint32_t stream_freq[4];
    uint8_t  stream_freq_valid[4];
    uint32_t ib;
    uint64_t ib_epoch;
    uint8_t  ib_valid;
    uint32_t light_en[8];
    uint8_t  light_valid[8];
    uint32_t sw_vp;
    uint8_t  sw_vp_valid;
    uint32_t tf[264][16];
    uint8_t  tf_valid[264];
    uint32_t vp[6];
    uint8_t  vp_valid;
    uint32_t scissor[4];
    uint8_t  scissor_valid;
    uint32_t vs_c[256 * 4];
    uint8_t  vs_c_valid[256];
    uint32_t ps_c[224 * 4];
    uint8_t  ps_c_valid[224];
    D3D9RefEntry refs[D3D9_REF_SLOTS];
    uint64_t total_calls;
    uint64_t filtered_calls;
    uint64_t coalesced_calls;
    uint64_t ref_folded_calls;
    uint64_t present_frames;
} D3D9ShadowCache;

static D3D9ShadowCache s_d3d9_cache;

static inline void d3d9_clear_dirty_states(void) {
    s_d3d9_cache.any_dirty = 0;
    memset(s_d3d9_cache.rs_dirty, 0, sizeof(s_d3d9_cache.rs_dirty));
    memset(s_d3d9_cache.ss_dirty, 0, sizeof(s_d3d9_cache.ss_dirty));
    s_d3d9_cache.ss_dirty_mask = 0;
    memset(s_d3d9_cache.tss_dirty, 0, sizeof(s_d3d9_cache.tss_dirty));
    s_d3d9_cache.tss_dirty_mask = 0;
}

static void d3d9_flush_pending_states(void) {
    if (!s_d3d9_cache.any_dirty || !s_orig_dispatch_d3d9 || s_d3d9_cache.device_handle == 0u) {
        return;
    }
    uint32_t dev = s_d3d9_cache.device_handle;
    s_d3d9_cache.any_dirty = 0;

    for (uint32_t w = 0; w < 4u; w++) {
        uint64_t mask = s_d3d9_cache.rs_dirty[w];
        if (!mask) continue;
        s_d3d9_cache.rs_dirty[w] = 0;
        while (mask) {
            uint32_t bit = (uint32_t)__builtin_ctzll(mask);
            mask &= mask - 1ULL;
            uint32_t st = (w << 6) | bit;
            uint32_t val = s_d3d9_cache.rs_pend[st];
            if (s_d3d9_cache.rs_valid[st] && s_d3d9_cache.rs[st] == val) continue;
            uint32_t call_args[3] = { dev, st, val };
            uint32_t ac = 0u;
            uint32_t tok = s_d3d9_cache.token_rs ? s_d3d9_cache.token_rs : (0x7e000000u | (2u << 12) | (57u << 4));
            uint32_t hr = s_orig_dispatch_d3d9(tok, call_args, &ac);
            if (hr == 0u) {
                s_d3d9_cache.rs[st] = val;
                s_d3d9_cache.rs_valid[st] = 1;
            }
        }
    }

    uint32_t sm_mask = s_d3d9_cache.ss_dirty_mask;
    s_d3d9_cache.ss_dirty_mask = 0;
    while (sm_mask) {
        uint32_t smp = (uint32_t)__builtin_ctz(sm_mask);
        sm_mask &= sm_mask - 1u;
        uint16_t tmask = s_d3d9_cache.ss_dirty[smp];
        s_d3d9_cache.ss_dirty[smp] = 0;
        while (tmask) {
            uint32_t type = (uint32_t)__builtin_ctz((uint32_t)tmask);
            tmask &= (uint16_t)(tmask - 1u);
            uint32_t val = s_d3d9_cache.ss_pend[smp][type];
            if (s_d3d9_cache.ss_valid[smp][type] && s_d3d9_cache.ss[smp][type] == val) continue;
            uint32_t call_args[4] = { dev, smp, type, val };
            uint32_t ac = 0u;
            uint32_t tok = s_d3d9_cache.token_ss ? s_d3d9_cache.token_ss : (0x7e000000u | (2u << 12) | (69u << 4));
            uint32_t hr = s_orig_dispatch_d3d9(tok, call_args, &ac);
            if (hr == 0u) {
                s_d3d9_cache.ss[smp][type] = val;
                s_d3d9_cache.ss_valid[smp][type] = 1;
            }
        }
    }

    uint32_t ts_mask = s_d3d9_cache.tss_dirty_mask;
    s_d3d9_cache.tss_dirty_mask = 0;
    while (ts_mask) {
        uint32_t stage = (uint32_t)__builtin_ctz(ts_mask);
        ts_mask &= ts_mask - 1u;
        uint64_t tmask = s_d3d9_cache.tss_dirty[stage];
        s_d3d9_cache.tss_dirty[stage] = 0;
        while (tmask) {
            uint32_t type = (uint32_t)__builtin_ctzll(tmask);
            tmask &= tmask - 1ULL;
            uint32_t val = s_d3d9_cache.tss_pend[stage][type];
            if (s_d3d9_cache.tss_valid[stage][type] && s_d3d9_cache.tss[stage][type] == val) continue;
            uint32_t call_args[4] = { dev, stage, type, val };
            uint32_t ac = 0u;
            uint32_t tok = s_d3d9_cache.token_tss ? s_d3d9_cache.token_tss : (0x7e000000u | (2u << 12) | (67u << 4));
            uint32_t hr = s_orig_dispatch_d3d9(tok, call_args, &ac);
            if (hr == 0u) {
                s_d3d9_cache.tss[stage][type] = val;
                s_d3d9_cache.tss_valid[stage][type] = 1;
            }
        }
    }
}

static void d3d9_cache_forget(void) {
    d3d9_clear_dirty_states();
    memset(s_d3d9_cache.rs_valid, 0, sizeof(s_d3d9_cache.rs_valid));
    memset(s_d3d9_cache.ss_valid, 0, sizeof(s_d3d9_cache.ss_valid));
    memset(s_d3d9_cache.tss_valid, 0, sizeof(s_d3d9_cache.tss_valid));
    memset(s_d3d9_cache.tex_valid, 0, sizeof(s_d3d9_cache.tex_valid));
    memset(s_d3d9_cache.stream_valid, 0, sizeof(s_d3d9_cache.stream_valid));
    memset(s_d3d9_cache.stream_freq_valid, 0, sizeof(s_d3d9_cache.stream_freq_valid));
    memset(s_d3d9_cache.light_valid, 0, sizeof(s_d3d9_cache.light_valid));
    memset(s_d3d9_cache.tf_valid, 0, sizeof(s_d3d9_cache.tf_valid));
    memset(s_d3d9_cache.vs_c_valid, 0, sizeof(s_d3d9_cache.vs_c_valid));
    memset(s_d3d9_cache.ps_c_valid, 0, sizeof(s_d3d9_cache.ps_c_valid));
    s_d3d9_cache.decl_valid = 0;
    s_d3d9_cache.fvf_valid = 0;
    s_d3d9_cache.vs_valid = 0;
    s_d3d9_cache.ps_valid = 0;
    s_d3d9_cache.ib_valid = 0;
    s_d3d9_cache.sw_vp_valid = 0;
    s_d3d9_cache.vp_valid = 0;
    s_d3d9_cache.scissor_valid = 0;
}

static inline int d3d9_is_foldable_kind(uint32_t kind) {
    return (kind == 3u) || (kind >= 6u && kind <= 10u);
}

static inline uint32_t d3d9_ref_bucket_base(uint32_t handle) {
    uint32_t h = ((handle >> 4) ^ (handle >> 12)) * 2654435761u;
    return (h & (D3D9_REF_BUCKETS - 1u)) * D3D9_REF_WAYS;
}

static void d3d9_ref_flush_entry(D3D9RefEntry *e) {
    if (!e || e->handle == 0u || e->extra_refs == 0u || !s_orig_dispatch_d3d9) return;
    uint32_t h = e->handle;
    while (e->extra_refs > 0u) {
        uint32_t ac = 0u;
        e->base_refs = s_orig_dispatch_d3d9(e->token_addref, &h, &ac);
        e->extra_refs--;
    }
}

static void d3d9_ref_flush_all(void) {
    for (uint32_t i = 0; i < D3D9_REF_SLOTS; i++) {
        if (s_d3d9_cache.refs[i].handle != 0u && s_d3d9_cache.refs[i].extra_refs > 0u) {
            d3d9_ref_flush_entry(&s_d3d9_cache.refs[i]);
        }
    }
    memset(s_d3d9_cache.refs, 0, sizeof(s_d3d9_cache.refs));
}

/* 8-way set-associative lookup: always scans all 8 ways (immune to tombstone breaks) */
static D3D9RefEntry *d3d9_ref_lookup(uint32_t handle, uint8_t kind) {
    if (handle == 0u) return NULL;
    uint32_t base = d3d9_ref_bucket_base(handle);
    for (uint32_t w = 0; w < D3D9_REF_WAYS; w++) {
        D3D9RefEntry *e = &s_d3d9_cache.refs[base + w];
        if (e->handle == handle && e->kind == kind) return e;
    }
    return NULL;
}

static void d3d9_ref_clear_handle(uint32_t handle, uint8_t kind) {
    D3D9RefEntry *e = d3d9_ref_lookup(handle, kind);
    if (e) {
        if (e->extra_refs > 0u) d3d9_ref_flush_entry(e);
        e->handle = 0u;
        e->base_refs = 0u;
        e->extra_refs = 0u;
        e->kind = 0u;
    }
}

static D3D9RefEntry *d3d9_ref_alloc(uint32_t handle, uint8_t kind) {
    if (handle == 0u) return NULL;
    uint32_t base = d3d9_ref_bucket_base(handle);
    D3D9RefEntry *empty = NULL;
    D3D9RefEntry *clean_victim = NULL;
    D3D9RefEntry *fold_victim = NULL;
    for (uint32_t w = 0; w < D3D9_REF_WAYS; w++) {
        D3D9RefEntry *e = &s_d3d9_cache.refs[base + w];
        if (e->handle == handle && e->kind == kind) return e;
        if (e->handle == 0u) {
            if (!empty) empty = e;
        } else if (e->base_refs != 0u) {
            if (e->extra_refs == 0u && !clean_victim) clean_victim = e;
            if (!fold_victim) fold_victim = e;
        }
    }
    if (empty) return empty;
    D3D9RefEntry *victim = clean_victim ? clean_victim : (fold_victim ? fold_victim : &s_d3d9_cache.refs[base]);
    if (victim->extra_refs > 0u) {
        d3d9_ref_flush_entry(victim);
    }
    victim->handle = 0u;
    victim->base_refs = 0u;
    victim->extra_refs = 0u;
    victim->kind = 0u;
    return victim;
}

static inline const void *d3d9_guest_ptr(uint32_t va, uint32_t len) {
    if (!g_p_mem_base || !*g_p_mem_base) return NULL;
    if (va < 0x00010000u || (uint64_t)va + (uint64_t)len > 0x80000000ULL) return NULL;
    return (const void *)((uintptr_t)(*g_p_mem_base) + (uintptr_t)va);
}

static inline void d3d9_cache_sync_device(uint32_t dev) {
    if (s_d3d9_cache.device_handle != dev) {
        d3d9_flush_pending_states();
        d3d9_cache_forget();
        s_d3d9_cache.device_handle = dev;
    }
}

static uint32_t hook_dispatchGuestD3D9(uint32_t token, const uint32_t *args, uint32_t *argumentCount) {
    if (!s_orig_dispatch_d3d9) return 0;
    if (!args || !argumentCount || token < 0x7e000000u || token >= 0x7e010000u) {
        return s_orig_dispatch_d3d9(token, args, argumentCount);
    }

    uint32_t off = token - 0x7e000000u;
    uint32_t kind = off >> 12;
    uint32_t method = (off >> 4) & 0xFFu;
    s_d3d9_cache.total_calls++;

    if (kind == 2u) {
        uint32_t dev = args[0];
        if (method == 17u) {
            d3d9_flush_pending_states();
            uint32_t hr = s_orig_dispatch_d3d9(token, args, argumentCount);
            if (hr == 0u) {
                s_d3d9_cache.present_frames++;
                if (roam_android_init_symbols() && g_p_esp && *g_p_esp) {
                    nfs_roam_frame_tick();
                } else {
                    g_frame_count++;
                    fe_spinners_tick();
                    lobby_frame_tick();
                }
                static void (*s_telemetry_present)(uint64_t) = NULL;
                static int s_telemetry_checked = 0;
                if (!s_telemetry_checked) {
                    s_telemetry_checked = 1;
                    void *h_gc = dlopen("libgraphics_cache.so", RTLD_NOLOAD | RTLD_GLOBAL);
                    if (!h_gc) h_gc = dlopen("libgraphics_cache.so", RTLD_LAZY | RTLD_GLOBAL);
                    if (h_gc) {
                        s_telemetry_present = (void (*)(uint64_t))dlsym(h_gc, "nfs_telemetry_record_present");
                    }
                    if (!s_telemetry_present) {
                        s_telemetry_present = (void (*)(uint64_t))dlsym(RTLD_DEFAULT, "nfs_telemetry_record_present");
                    }
                }
                if (s_telemetry_present) {
                    struct timespec ts;
                    clock_gettime(CLOCK_MONOTONIC, &ts);
                    uint64_t now_ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
                    s_telemetry_present(now_ns);
                }
                if ((s_d3d9_cache.present_frames == 60u || (s_d3d9_cache.present_frames % 300u) == 0u) &&
                    s_d3d9_cache.total_calls > 0u) {
                    uint64_t saved = s_d3d9_cache.filtered_calls + s_d3d9_cache.coalesced_calls + s_d3d9_cache.ref_folded_calls;
                    double pct = (double)saved * 100.0 / (double)s_d3d9_cache.total_calls;
                    __android_log_print(ANDROID_LOG_INFO, "NFSU2-D3D9Filter",
                        "Filtered %llu state + %llu coalesced + %llu ref = %llu / %llu D3D9 calls (%.1f%%) over %llu frames",
                        (unsigned long long)s_d3d9_cache.filtered_calls,
                        (unsigned long long)s_d3d9_cache.coalesced_calls,
                        (unsigned long long)s_d3d9_cache.ref_folded_calls,
                        (unsigned long long)saved,
                        (unsigned long long)s_d3d9_cache.total_calls,
                        pct,
                        (unsigned long long)s_d3d9_cache.present_frames);
                }
            }
            return hr;
        }

        /* Flush any deferred RS/SS/TSS writes before any draw, clear, query, scene boundary, or state block */
        if (s_d3d9_cache.any_dirty &&
            (method == 81u || method == 82u || method == 83u || method == 84u ||
             method == 115u || method == 116u || method == 43u || method == 41u ||
             method == 42u || method == 34u || method == 35u || method == 37u ||
             method == 39u || method == 58u || method == 66u || method == 68u ||
             method == 85u || method == 59u || method == 60u || method == 61u)) {
            d3d9_flush_pending_states();
        }

        /* Clear any stale ref-cache slot if D3D9 Create* reuses a previously freed guest handle */
        if (method == 23u || method == 26u || method == 27u ||
            method == 86u || method == 91u || method == 106u) {
            uint32_t hr = s_orig_dispatch_d3d9(token, args, argumentCount);
            if (hr == 0u) {
                uint32_t out_va = 0u;
                uint8_t out_kind = 0u;
                if (method == 23u)       { out_va = args[7]; out_kind = 3u; }
                else if (method == 26u)  { out_va = args[5]; out_kind = 6u; }
                else if (method == 27u)  { out_va = args[5]; out_kind = 7u; }
                else if (method == 86u)  { out_va = args[2]; out_kind = 10u; }
                else if (method == 91u)  { out_va = args[2]; out_kind = 8u; }
                else if (method == 106u) { out_va = args[2]; out_kind = 9u; }
                const uint32_t *p_out = (const uint32_t *)d3d9_guest_ptr(out_va, 4u);
                if (p_out && *p_out != 0u) {
                    d3d9_ref_clear_handle(*p_out, out_kind);
                }
            }
            return hr;
        }

        if (method == 60u) {
            uint32_t hr = s_orig_dispatch_d3d9(token, args, argumentCount);
            if (hr == 0u) s_d3d9_cache.in_state_block = 1;
            return hr;
        }
        if (method == 61u) {
            uint32_t hr = s_orig_dispatch_d3d9(token, args, argumentCount);
            s_d3d9_cache.in_state_block = 0;
            d3d9_cache_forget();
            return hr;
        }
        if (method == 16u) {
            d3d9_clear_dirty_states();
            d3d9_ref_flush_all();
            uint32_t hr = s_orig_dispatch_d3d9(token, args, argumentCount);
            s_d3d9_cache.in_state_block = 0;
            d3d9_cache_forget();
            s_d3d9_cache.epoch++;
            return hr;
        }
        if (method == 2u) {
            d3d9_flush_pending_states();
            d3d9_ref_flush_all();
            uint32_t refs = s_orig_dispatch_d3d9(token, args, argumentCount);
            if (refs == 0u) {
                s_d3d9_cache.in_state_block = 0;
                s_d3d9_cache.device_handle = 0;
                d3d9_cache_forget();
                s_d3d9_cache.epoch++;
            }
            return refs;
        }
        if (method == 37u || method == 34u) {
            uint32_t hr = s_orig_dispatch_d3d9(token, args, argumentCount);
            memset(s_d3d9_cache.tex_valid, 0, sizeof(s_d3d9_cache.tex_valid));
            s_d3d9_cache.vp_valid = 0;
            s_d3d9_cache.scissor_valid = 0;
            s_d3d9_cache.epoch++;
            return hr;
        }
        if (method == 39u) {
            uint32_t hr = s_orig_dispatch_d3d9(token, args, argumentCount);
            s_d3d9_cache.vp_valid = 0;
            return hr;
        }
        if (method == 46u) {
            uint32_t hr = s_orig_dispatch_d3d9(token, args, argumentCount);
            if (args[1] < 264u) s_d3d9_cache.tf_valid[args[1]] = 0;
            return hr;
        }

        if (!s_d3d9_cache.in_state_block && dev != 0u) {
            int same_dev = (s_d3d9_cache.device_handle == dev);
            switch (method) {
            case 57u: {
                uint32_t st = args[1], val = args[2];
                if (st <= 209u) {
                    if (!same_dev) d3d9_cache_sync_device(dev);
                    uint32_t w = st >> 6;
                    uint64_t bit = 1ULL << (st & 63u);
                    if (s_d3d9_cache.rs_valid[st] && s_d3d9_cache.rs[st] == val) {
                        if (s_d3d9_cache.rs_dirty[w] & bit) {
                            s_d3d9_cache.rs_dirty[w] &= ~bit;
                            s_d3d9_cache.coalesced_calls++;
                        } else {
                            s_d3d9_cache.filtered_calls++;
                        }
                        *argumentCount = 3u;
                        return 0u;
                    }
                    if (s_d3d9_cache.rs_dirty[w] & bit) {
                        s_d3d9_cache.coalesced_calls++;
                    }
                    s_d3d9_cache.token_rs = token;
                    s_d3d9_cache.rs_pend[st] = val;
                    s_d3d9_cache.rs_dirty[w] |= bit;
                    s_d3d9_cache.any_dirty = 1;
                    *argumentCount = 3u;
                    return 0u;
                }
                d3d9_flush_pending_states();
                uint32_t hr = s_orig_dispatch_d3d9(token, args, argumentCount);
                if (hr == 0u && st < 256u) {
                    d3d9_cache_sync_device(dev);
                    s_d3d9_cache.rs[st] = val;
                    s_d3d9_cache.rs_valid[st] = 1;
                }
                return hr;
            }
            case 69u: {
                uint32_t smp = args[1], type = args[2], val = args[3];
                if (smp < 16u && type >= 1u && type <= 13u) {
                    if (!same_dev) d3d9_cache_sync_device(dev);
                    uint16_t bit = (uint16_t)(1u << type);
                    if (s_d3d9_cache.ss_valid[smp][type] && s_d3d9_cache.ss[smp][type] == val) {
                        if (s_d3d9_cache.ss_dirty[smp] & bit) {
                            s_d3d9_cache.ss_dirty[smp] &= (uint16_t)~bit;
                            if (s_d3d9_cache.ss_dirty[smp] == 0u) s_d3d9_cache.ss_dirty_mask &= ~(1u << smp);
                            s_d3d9_cache.coalesced_calls++;
                        } else {
                            s_d3d9_cache.filtered_calls++;
                        }
                        *argumentCount = 4u;
                        return 0u;
                    }
                    if (s_d3d9_cache.ss_dirty[smp] & bit) {
                        s_d3d9_cache.coalesced_calls++;
                    }
                    s_d3d9_cache.token_ss = token;
                    s_d3d9_cache.ss_pend[smp][type] = val;
                    s_d3d9_cache.ss_dirty[smp] |= bit;
                    s_d3d9_cache.ss_dirty_mask |= (1u << smp);
                    s_d3d9_cache.any_dirty = 1;
                    *argumentCount = 4u;
                    return 0u;
                }
                d3d9_flush_pending_states();
                uint32_t hr = s_orig_dispatch_d3d9(token, args, argumentCount);
                if (hr == 0u && smp < 16u && type < 16u) {
                    d3d9_cache_sync_device(dev);
                    s_d3d9_cache.ss[smp][type] = val;
                    s_d3d9_cache.ss_valid[smp][type] = 1;
                }
                return hr;
            }
            case 67u: {
                uint32_t stage = args[1], type = args[2], val = args[3];
                if (stage < 8u && type >= 1u && type <= 32u) {
                    if (!same_dev) d3d9_cache_sync_device(dev);
                    uint64_t bit = 1ULL << type;
                    if (s_d3d9_cache.tss_valid[stage][type] && s_d3d9_cache.tss[stage][type] == val) {
                        if (s_d3d9_cache.tss_dirty[stage] & bit) {
                            s_d3d9_cache.tss_dirty[stage] &= ~bit;
                            if (s_d3d9_cache.tss_dirty[stage] == 0ULL) s_d3d9_cache.tss_dirty_mask &= ~(1u << stage);
                            s_d3d9_cache.coalesced_calls++;
                        } else {
                            s_d3d9_cache.filtered_calls++;
                        }
                        *argumentCount = 4u;
                        return 0u;
                    }
                    if (s_d3d9_cache.tss_dirty[stage] & bit) {
                        s_d3d9_cache.coalesced_calls++;
                    }
                    s_d3d9_cache.token_tss = token;
                    s_d3d9_cache.tss_pend[stage][type] = val;
                    s_d3d9_cache.tss_dirty[stage] |= bit;
                    s_d3d9_cache.tss_dirty_mask |= (1u << stage);
                    s_d3d9_cache.any_dirty = 1;
                    *argumentCount = 4u;
                    return 0u;
                }
                d3d9_flush_pending_states();
                uint32_t hr = s_orig_dispatch_d3d9(token, args, argumentCount);
                if (hr == 0u && stage < 8u && type < 33u) {
                    d3d9_cache_sync_device(dev);
                    s_d3d9_cache.tss[stage][type] = val;
                    s_d3d9_cache.tss_valid[stage][type] = 1;
                }
                return hr;
            }
            case 75u: {
                const void *src = d3d9_guest_ptr(args[1], 16u);
                if (same_dev && src && s_d3d9_cache.scissor_valid &&
                    memcmp(s_d3d9_cache.scissor, src, 16u) == 0) {
                    *argumentCount = 2u;
                    s_d3d9_cache.filtered_calls++;
                    return 0u;
                }
                uint32_t hr = s_orig_dispatch_d3d9(token, args, argumentCount);
                if (hr == 0u && src) {
                    d3d9_cache_sync_device(dev);
                    memcpy(s_d3d9_cache.scissor, src, 16u);
                    s_d3d9_cache.scissor_valid = 1;
                }
                return hr;
            }
            case 65u: {
                uint32_t stage = args[1], tex_h = args[2];
                if (same_dev && stage < 16u && s_d3d9_cache.tex_valid[stage] &&
                    s_d3d9_cache.tex[stage] == tex_h && s_d3d9_cache.tex_epoch[stage] == s_d3d9_cache.epoch) {
                    *argumentCount = 3u;
                    s_d3d9_cache.filtered_calls++;
                    return 0u;
                }
                uint32_t hr = s_orig_dispatch_d3d9(token, args, argumentCount);
                if (hr == 0u && stage < 16u) {
                    d3d9_cache_sync_device(dev);
                    s_d3d9_cache.tex[stage] = tex_h;
                    s_d3d9_cache.tex_epoch[stage] = s_d3d9_cache.epoch;
                    s_d3d9_cache.tex_valid[stage] = 1;
                }
                return hr;
            }
            case 87u: {
                uint32_t decl_h = args[1];
                if (same_dev && s_d3d9_cache.decl_valid &&
                    s_d3d9_cache.decl == decl_h && s_d3d9_cache.decl_epoch == s_d3d9_cache.epoch) {
                    *argumentCount = 2u;
                    s_d3d9_cache.filtered_calls++;
                    return 0u;
                }
                uint32_t hr = s_orig_dispatch_d3d9(token, args, argumentCount);
                if (hr == 0u) {
                    d3d9_cache_sync_device(dev);
                    s_d3d9_cache.decl = decl_h;
                    s_d3d9_cache.decl_epoch = s_d3d9_cache.epoch;
                    s_d3d9_cache.decl_valid = 1;
                    s_d3d9_cache.fvf_valid = 0;
                }
                return hr;
            }
            case 89u: {
                uint32_t fvf_val = args[1];
                if (same_dev && s_d3d9_cache.fvf_valid && s_d3d9_cache.fvf == fvf_val) {
                    *argumentCount = 2u;
                    s_d3d9_cache.filtered_calls++;
                    return 0u;
                }
                uint32_t hr = s_orig_dispatch_d3d9(token, args, argumentCount);
                if (hr == 0u) {
                    d3d9_cache_sync_device(dev);
                    s_d3d9_cache.fvf = fvf_val;
                    s_d3d9_cache.fvf_valid = 1;
                    s_d3d9_cache.decl_valid = 0;
                }
                return hr;
            }
            case 92u: {
                uint32_t sh = args[1];
                if (same_dev && s_d3d9_cache.vs_valid &&
                    s_d3d9_cache.vs == sh && s_d3d9_cache.vs_epoch == s_d3d9_cache.epoch) {
                    *argumentCount = 2u;
                    s_d3d9_cache.filtered_calls++;
                    return 0u;
                }
                uint32_t hr = s_orig_dispatch_d3d9(token, args, argumentCount);
                if (hr == 0u) {
                    d3d9_cache_sync_device(dev);
                    s_d3d9_cache.vs = sh;
                    s_d3d9_cache.vs_epoch = s_d3d9_cache.epoch;
                    s_d3d9_cache.vs_valid = 1;
                }
                return hr;
            }
            case 107u: {
                uint32_t sh = args[1];
                if (same_dev && s_d3d9_cache.ps_valid &&
                    s_d3d9_cache.ps == sh && s_d3d9_cache.ps_epoch == s_d3d9_cache.epoch) {
                    *argumentCount = 2u;
                    s_d3d9_cache.filtered_calls++;
                    return 0u;
                }
                uint32_t hr = s_orig_dispatch_d3d9(token, args, argumentCount);
                if (hr == 0u) {
                    d3d9_cache_sync_device(dev);
                    s_d3d9_cache.ps = sh;
                    s_d3d9_cache.ps_epoch = s_d3d9_cache.epoch;
                    s_d3d9_cache.ps_valid = 1;
                }
                return hr;
            }
            case 100u: {
                uint32_t stream = args[1], buf = args[2], off_b = args[3], stride = args[4];
                if (same_dev && stream < 4u && s_d3d9_cache.stream_valid[stream] &&
                    s_d3d9_cache.stream_buf[stream] == buf &&
                    s_d3d9_cache.stream_off[stream] == off_b &&
                    s_d3d9_cache.stream_stride[stream] == stride &&
                    s_d3d9_cache.stream_epoch[stream] == s_d3d9_cache.epoch) {
                    *argumentCount = 5u;
                    s_d3d9_cache.filtered_calls++;
                    return 0u;
                }
                uint32_t hr = s_orig_dispatch_d3d9(token, args, argumentCount);
                if (hr == 0u && stream < 4u) {
                    d3d9_cache_sync_device(dev);
                    s_d3d9_cache.stream_buf[stream] = buf;
                    s_d3d9_cache.stream_off[stream] = off_b;
                    s_d3d9_cache.stream_stride[stream] = stride;
                    s_d3d9_cache.stream_epoch[stream] = s_d3d9_cache.epoch;
                    s_d3d9_cache.stream_valid[stream] = 1;
                }
                return hr;
            }
            case 102u: {
                uint32_t stream = args[1], setting = args[2];
                if (same_dev && stream < 4u && s_d3d9_cache.stream_freq_valid[stream] &&
                    s_d3d9_cache.stream_freq[stream] == setting) {
                    *argumentCount = 3u;
                    s_d3d9_cache.filtered_calls++;
                    return 0u;
                }
                uint32_t hr = s_orig_dispatch_d3d9(token, args, argumentCount);
                if (hr == 0u && stream < 4u) {
                    d3d9_cache_sync_device(dev);
                    s_d3d9_cache.stream_freq[stream] = setting;
                    s_d3d9_cache.stream_freq_valid[stream] = 1;
                }
                return hr;
            }
            case 104u: {
                uint32_t ib_h = args[1];
                if (same_dev && s_d3d9_cache.ib_valid &&
                    s_d3d9_cache.ib == ib_h && s_d3d9_cache.ib_epoch == s_d3d9_cache.epoch) {
                    *argumentCount = 2u;
                    s_d3d9_cache.filtered_calls++;
                    return 0u;
                }
                uint32_t hr = s_orig_dispatch_d3d9(token, args, argumentCount);
                if (hr == 0u) {
                    d3d9_cache_sync_device(dev);
                    s_d3d9_cache.ib = ib_h;
                    s_d3d9_cache.ib_epoch = s_d3d9_cache.epoch;
                    s_d3d9_cache.ib_valid = 1;
                }
                return hr;
            }
            case 53u: {
                uint32_t idx = args[1], en = args[2] ? 1u : 0u;
                if (same_dev && idx < 8u && s_d3d9_cache.light_valid[idx] && s_d3d9_cache.light_en[idx] == en) {
                    *argumentCount = 3u;
                    s_d3d9_cache.filtered_calls++;
                    return 0u;
                }
                uint32_t hr = s_orig_dispatch_d3d9(token, args, argumentCount);
                if (hr == 0u && idx < 8u) {
                    d3d9_cache_sync_device(dev);
                    s_d3d9_cache.light_en[idx] = en;
                    s_d3d9_cache.light_valid[idx] = 1;
                }
                return hr;
            }
            case 77u: {
                uint32_t sw = args[1] ? 1u : 0u;
                if (same_dev && s_d3d9_cache.sw_vp_valid && s_d3d9_cache.sw_vp == sw) {
                    *argumentCount = 2u;
                    s_d3d9_cache.filtered_calls++;
                    return 0u;
                }
                uint32_t hr = s_orig_dispatch_d3d9(token, args, argumentCount);
                if (hr == 0u) {
                    d3d9_cache_sync_device(dev);
                    s_d3d9_cache.sw_vp = sw;
                    s_d3d9_cache.sw_vp_valid = 1;
                }
                return hr;
            }
            case 44u: {
                uint32_t st = args[1];
                const void *src = (st < 264u) ? d3d9_guest_ptr(args[2], 64u) : NULL;
                if (same_dev && src && s_d3d9_cache.tf_valid[st] &&
                    memcmp(s_d3d9_cache.tf[st], src, 64u) == 0) {
                    *argumentCount = 3u;
                    s_d3d9_cache.filtered_calls++;
                    return 0u;
                }
                uint32_t hr = s_orig_dispatch_d3d9(token, args, argumentCount);
                if (hr == 0u && src) {
                    d3d9_cache_sync_device(dev);
                    memcpy(s_d3d9_cache.tf[st], src, 64u);
                    s_d3d9_cache.tf_valid[st] = 1;
                }
                return hr;
            }
            case 47u: {
                const void *src = d3d9_guest_ptr(args[1], 24u);
                if (same_dev && src && s_d3d9_cache.vp_valid &&
                    memcmp(s_d3d9_cache.vp, src, 24u) == 0) {
                    *argumentCount = 2u;
                    s_d3d9_cache.filtered_calls++;
                    return 0u;
                }
                uint32_t hr = s_orig_dispatch_d3d9(token, args, argumentCount);
                if (hr == 0u && src) {
                    d3d9_cache_sync_device(dev);
                    memcpy(s_d3d9_cache.vp, src, 24u);
                    s_d3d9_cache.vp_valid = 1;
                }
                return hr;
            }
            case 94u: {
                uint32_t start = args[1], cnt = args[3];
                const void *src = (start < 256u && cnt > 0u && cnt <= 256u - start)
                    ? d3d9_guest_ptr(args[2], cnt * 16u) : NULL;
                if (same_dev && src) {
                    int all_valid = 1;
                    for (uint32_t i = 0; i < cnt; i++) {
                        if (!s_d3d9_cache.vs_c_valid[start + i]) { all_valid = 0; break; }
                    }
                    if (all_valid && memcmp(&s_d3d9_cache.vs_c[start * 4u], src, (size_t)cnt * 16u) == 0) {
                        *argumentCount = 4u;
                        s_d3d9_cache.filtered_calls++;
                        return 0u;
                    }
                }
                uint32_t hr = s_orig_dispatch_d3d9(token, args, argumentCount);
                if (hr == 0u && src) {
                    d3d9_cache_sync_device(dev);
                    memcpy(&s_d3d9_cache.vs_c[start * 4u], src, (size_t)cnt * 16u);
                    memset(&s_d3d9_cache.vs_c_valid[start], 1, cnt);
                }
                return hr;
            }
            case 109u: {
                uint32_t start = args[1], cnt = args[3];
                const void *src = (start < 224u && cnt > 0u && cnt <= 224u - start)
                    ? d3d9_guest_ptr(args[2], cnt * 16u) : NULL;
                if (same_dev && src) {
                    int all_valid = 1;
                    for (uint32_t i = 0; i < cnt; i++) {
                        if (!s_d3d9_cache.ps_c_valid[start + i]) { all_valid = 0; break; }
                    }
                    if (all_valid && memcmp(&s_d3d9_cache.ps_c[start * 4u], src, (size_t)cnt * 16u) == 0) {
                        *argumentCount = 4u;
                        s_d3d9_cache.filtered_calls++;
                        return 0u;
                    }
                }
                uint32_t hr = s_orig_dispatch_d3d9(token, args, argumentCount);
                if (hr == 0u && src) {
                    d3d9_cache_sync_device(dev);
                    memcpy(&s_d3d9_cache.ps_c[start * 4u], src, (size_t)cnt * 16u);
                    memset(&s_d3d9_cache.ps_c_valid[start], 1, cnt);
                }
                return hr;
            }
            default:
                break;
            }
        }
        return s_orig_dispatch_d3d9(token, args, argumentCount);
    }

    if (kind == 13u && method == 3u) {
        d3d9_flush_pending_states();
        uint32_t hr = s_orig_dispatch_d3d9(token, args, argumentCount);
        if (hr == 0u) {
            g_frame_count++;
            s_d3d9_cache.present_frames++;
            fe_spinners_tick();
            lobby_frame_tick();
        }
        return hr;
    }

    if (kind == 11u && (method == 4u || method == 5u)) {
        d3d9_flush_pending_states();
        uint32_t hr = s_orig_dispatch_d3d9(token, args, argumentCount);
        if (method == 5u) d3d9_cache_forget();
        return hr;
    }

    if (kind == 1u && method == 16u) {
        d3d9_clear_dirty_states();
        d3d9_ref_flush_all();
        uint32_t args_copy[7];
        const uint32_t *call_args = args;
        if (args[4] & 0x00000004u) {
            memcpy(args_copy, args, sizeof(args_copy));
            args_copy[4] &= ~0x00000004u; /* Strip D3DCREATE_MULTITHREADED (guest is already serialized) */
            call_args = args_copy;
            __android_log_print(ANDROID_LOG_INFO, "NFSU2-D3D9Filter",
                "Stripped D3DCREATE_MULTITHREADED from CreateDevice BehaviorFlags (0x%x -> 0x%x)",
                args[4], args_copy[4]);
        }
        uint32_t hr = s_orig_dispatch_d3d9(token, call_args, argumentCount);
        s_d3d9_cache.in_state_block = 0;
        s_d3d9_cache.device_handle = 0;
        d3d9_cache_forget();
        s_d3d9_cache.epoch++;
        return hr;
    }

    /* Textures that hand out child surfaces via GetSurfaceLevel (3.18) use parent/child retirement
     * semantics in d3d9_bridge; flush any folded refs and pin them non-foldable. */
    if (kind == 3u && method == 18u && args[0] != 0u) {
        D3D9RefEntry *e = d3d9_ref_alloc(args[0], 3u);
        if (e) {
            if (e->handle == args[0] && e->kind == 3u && e->extra_refs > 0u) {
                d3d9_ref_flush_entry(e);
            }
            e->handle = args[0];
            e->kind = 3u;
            e->base_refs = 0u; /* sentinel: do not fold AddRef/Release on this parent texture */
            e->extra_refs = 0u;
        }
        return s_orig_dispatch_d3d9(token, args, argumentCount);
    }

    /* Paired transient AddRef (method 1) / Release (method 2) folding for non-subresource D3D9 objects */
    if (d3d9_is_foldable_kind(kind)) {
        uint32_t handle = args[0];
        if (method == 1u && handle != 0u) {
            D3D9RefEntry *e = d3d9_ref_lookup(handle, (uint8_t)kind);
            if (e) {
                if (e->base_refs == 0u) {
                    /* Pinned non-foldable (parent texture with child surfaces) */
                    return s_orig_dispatch_d3d9(token, args, argumentCount);
                }
                if (e->extra_refs < 0x7fffffffu) {
                    e->extra_refs++;
                    *argumentCount = 1u;
                    s_d3d9_cache.ref_folded_calls++;
                    return e->base_refs + e->extra_refs;
                }
            }
            uint32_t refs = s_orig_dispatch_d3d9(token, args, argumentCount);
            if (refs >= 1u) {
                e = d3d9_ref_alloc(handle, (uint8_t)kind);
                if (e) {
                    e->handle = handle;
                    e->token_addref = token;
                    e->base_refs = refs;
                    e->extra_refs = 0u;
                    e->kind = (uint8_t)kind;
                }
            }
            return refs;
        }
        if (method == 2u && handle != 0u) {
            D3D9RefEntry *e = d3d9_ref_lookup(handle, (uint8_t)kind);
            if (e && e->base_refs >= 1u && e->extra_refs > 0u) {
                e->extra_refs--;
                *argumentCount = 1u;
                s_d3d9_cache.ref_folded_calls++;
                return e->base_refs + e->extra_refs;
            }
            uint32_t refs = s_orig_dispatch_d3d9(token, args, argumentCount);
            if (refs == 0u) {
                if (e) {
                    e->handle = 0u;
                    e->base_refs = 0u;
                    e->extra_refs = 0u;
                    e->kind = 0u;
                }
                s_d3d9_cache.epoch++;
            } else if (e && e->base_refs != 0u) {
                e->base_refs = refs;
            }
            return refs;
        }
    }

    if (method == 2u && ((kind >= 3u && kind <= 10u) || kind == 14u)) {
        uint32_t refs = s_orig_dispatch_d3d9(token, args, argumentCount);
        if (refs == 0u) s_d3d9_cache.epoch++;
        return refs;
    }

    return s_orig_dispatch_d3d9(token, args, argumentCount);
}

static void hook_nfs_widescreen_apply_frame_rate(void) {
    if (!g_p_mem_base || !*g_p_mem_base) return;
    /* Disarm SPEED2.EXE internal busy-spin frame limiter (0x865558); host FramePacer owns pacing */
    if (rh_mem_committed(0x00865558u, 4)) MRF32(0x00865558u) = 0.0f;
    if (rh_mem_committed(0x007fb710u, 8)) {
        MRF32(0x007fb710u) = 0.0f;
        MRF32(0x007fb714u) = 3.0f;
    }
    if (rh_mem_committed(0x007875bcu, 4)) MRF32(0x007875bcu) = 1.0f / 60.0f;
    if (rh_mem_committed(0x00865198u, 4) && rh_mem_committed(0x007fc858u, 4)) {
        float rdt = MRF32(0x00865198u);
        if (rdt < 1.0f / 240.0f) rdt = 1.0f / 240.0f;
        else if (rdt > 0.25f) rdt = 0.25f;
        MRF32(0x007fc858u) = rdt;
    }
    if (s_lib_base && *(uint8_t *)(s_lib_base + 0x97f7300)) {
        float *p_hud_offset = (float *)(s_lib_base + 0x97f7304);
        if (*p_hud_offset > 106.666667f) {
            *p_hud_offset = 106.666667f;
        }
    }
}

/* =========================================================================
 * Native In-Game "Advanced Options" & "Modloader" Menus (Display Options)
 * ========================================================================= */
#define ADV_OPT_COUNT     2
#define ADV_MAX_WIDGETS   24
#define MOD_WIDGET_BASE   100
#define MOD_MAX_UI_ITEMS  14

typedef struct {
    uint32_t ptr;
    int      id;
} AdvWidgetSlot;

typedef struct {
    char name[128];
    int  builtin;
    int  enabled_cfg;
    int  boot_enabled;
} ModUiEntry;

static uint32_t      s_adv_btn_ptr = 0u;
static uint32_t      s_mod_btn_ptr = 0u;
static int           s_adv_screen_active = 0; /* 0 = stock, 1 = Advanced Options, 2 = Modloader */
static uint32_t      s_adv_screen_ptr = 0u;
static AdvWidgetSlot s_adv_widgets[ADV_MAX_WIDGETS];
static int           s_adv_widget_count = 0;
static uint32_t      s_adv_str_buf = 0u;

static int           s_modloader_boot_enabled = 0;
static int           s_modloader_cfg_enabled = 0;
static int           s_modloader_cfg_explicit = 0;
static int           s_modloader_loaded_count = 0;
static ModUiEntry    s_mod_ui_entries[MOD_MAX_UI_ITEMS];
static int           s_mod_ui_count = 0;

static const char *modloader_game_dir(void) {
    const char *d = getenv("NFSU2_DATA_DIR");
    return (d && d[0]) ? d : "/storage/emulated/0/nfsu2";
}

static int modloader_is_builtin_asi(const char *name) {
    if (!name) return 0;
    return (strcasecmp(name, "NFSUnderground2.WidescreenFix.asi") == 0 ||
            strcasecmp(name, "NFSU2FreeRoam.asi") == 0);
}

static void modloader_load_state(int is_boot) {
    const char *gdir = modloader_game_dir();
    const char *env = getenv("NFSU2_ASI_LOADER");
    int env_on = (env && (strcmp(env, "1") == 0 || strcasecmp(env, "on") == 0 || strcasecmp(env, "true") == 0));

    s_modloader_cfg_explicit = 0;
    s_modloader_cfg_enabled = env_on;
    s_mod_ui_count = 0;

    char scripts_dir[1024];
    snprintf(scripts_dir, sizeof(scripts_dir), "%s/scripts", gdir);
    DIR *dp = opendir(scripts_dir);
    if (dp) {
        struct dirent *de;
        while ((de = readdir(dp)) != NULL && s_mod_ui_count < MOD_MAX_UI_ITEMS) {
            size_t nl = strlen(de->d_name);
            if (nl <= 4 || strcasecmp(de->d_name + nl - 4, ".asi") != 0) continue;
            ModUiEntry *e = &s_mod_ui_entries[s_mod_ui_count++];
            memset(e, 0, sizeof(*e));
            snprintf(e->name, sizeof(e->name), "%s", de->d_name);
            e->builtin = modloader_is_builtin_asi(e->name);
            e->enabled_cfg = e->builtin ? 0 : 1;
            e->boot_enabled = e->enabled_cfg;
        }
        closedir(dp);
    }

    char cfg_path[1024];
    snprintf(cfg_path, sizeof(cfg_path), "%s/scripts/modloader.cfg", gdir);
    FILE *fp = fopen(cfg_path, "r");
    if (fp) {
        char line[512];
        while (fgets(line, sizeof(line), fp)) {
            char *p = line;
            while (*p == ' ' || *p == '\t') p++;
            if (strncasecmp(p, "enabled=", 8) == 0) {
                s_modloader_cfg_enabled = (atoi(p + 8) != 0) ? 1 : 0;
                s_modloader_cfg_explicit = 1;
            } else if (strncasecmp(p, "mod.", 4) == 0) {
                char *eq = strchr(p + 4, '=');
                if (eq) {
                    *eq = '\0';
                    int val = (atoi(eq + 1) != 0) ? 1 : 0;
                    for (int i = 0; i < s_mod_ui_count; i++) {
                        if (strcasecmp(s_mod_ui_entries[i].name, p + 4) == 0) {
                            s_mod_ui_entries[i].enabled_cfg = val;
                            break;
                        }
                    }
                }
            }
        }
        fclose(fp);
    }

    if (is_boot) {
        s_modloader_boot_enabled = s_modloader_cfg_enabled;
        for (int i = 0; i < s_mod_ui_count; i++) {
            s_mod_ui_entries[i].boot_enabled = s_mod_ui_entries[i].enabled_cfg;
        }
    }
}

static void modloader_save_state(void) {
    const char *gdir = modloader_game_dir();
    char scripts_dir[1024], cfg_path[1024];
    snprintf(scripts_dir, sizeof(scripts_dir), "%s/scripts", gdir);
    mkdir(scripts_dir, 0775);
    snprintf(cfg_path, sizeof(cfg_path), "%s/scripts/modloader.cfg", gdir);
    FILE *fp = fopen(cfg_path, "w");
    if (!fp) return;
    fprintf(fp, "# NFSU2 Revived Android Modloader Config\n");
    fprintf(fp, "enabled=%d\n", s_modloader_cfg_enabled ? 1 : 0);
    for (int i = 0; i < s_mod_ui_count; i++) {
        fprintf(fp, "mod.%s=%d\n", s_mod_ui_entries[i].name, s_mod_ui_entries[i].enabled_cfg ? 1 : 0);
    }
    fclose(fp);
}

static int asi_mem_committed_cb(uint32_t va, uint32_t len) {
    return rh_mem_committed(va, len);
}

static void hook_nfs_widescreen_init(const char *game_root) {
    if (s_orig_widescreen_init) {
        s_orig_widescreen_init(game_root);
    }
    /* ASI Modloader is disabled by default in v1.0.7 (reserved for 1.1.beta) */
    s_modloader_boot_enabled = 0;
    s_modloader_cfg_enabled = 0;
    return;
}

static uint32_t adv_guest_call_direct(recomp_void_func_t target, uint32_t ecx, uint32_t edx, int n, const uint32_t *args) {
    if (!target || !g_p_mem_base || !*g_p_mem_base || !g_p_esp || *g_p_esp == 0u) return 0u;

    uint32_t saved_esp = *g_p_esp;
    uint32_t saved_eax = g_p_eax ? *g_p_eax : 0u;
    uint32_t saved_ecx = g_p_ecx ? *g_p_ecx : 0u;
    uint32_t saved_edx = g_p_edx ? *g_p_edx : 0u;
    uint32_t saved_ebx = g_p_ebx ? *g_p_ebx : 0u;
    uint32_t saved_ebp = g_p_ebp ? *g_p_ebp : 0u;
    uint32_t saved_esi = g_p_esi ? *g_p_esi : 0u;
    uint32_t saved_edi = g_p_edi ? *g_p_edi : 0u;

    for (int i = n - 1; i >= 0; i--) {
        *g_p_esp -= 4u;
        MR32(*g_p_esp) = args[i];
    }
    *g_p_esp -= 4u;
    MR32(*g_p_esp) = 0x00581475u;

    if (g_p_ecx) *g_p_ecx = ecx;
    if (g_p_edx) *g_p_edx = edx;

    target();

    uint32_t result = g_p_eax ? *g_p_eax : 0u;

    *g_p_esp = saved_esp;
    if (g_p_eax) *g_p_eax = saved_eax;
    if (g_p_ecx) *g_p_ecx = saved_ecx;
    if (g_p_edx) *g_p_edx = saved_edx;
    if (g_p_ebx) *g_p_ebx = saved_ebx;
    if (g_p_ebp) *g_p_ebp = saved_ebp;
    if (g_p_esi) *g_p_esi = saved_esi;
    if (g_p_edi) *g_p_edi = saved_edi;

    return result;
}

static uint32_t adv_guest_call(uint32_t fn_va, uint32_t ecx, uint32_t edx, int n, const uint32_t *args) {
    if (!g_p_recomp_lookup) return 0u;
    recomp_void_func_t target = (recomp_void_func_t)g_p_recomp_lookup(fn_va);
    return adv_guest_call_direct(target, ecx, edx, n, args);
}

static void adv_set_fe_str(uint32_t fe_obj, const char *text) {
    if (!fe_obj || !text || !g_p_mem_base || !*g_p_mem_base) return;
    if (s_adv_str_buf == 0u || !rh_mem_committed(s_adv_str_buf, 128)) {
        uint32_t sz = 256u;
        s_adv_str_buf = adv_guest_call(0x00575620u, 0u, 0u, 1, &sz);
    }
    if (s_adv_str_buf == 0u || !rh_mem_committed(s_adv_str_buf, 128)) return;
    char *dst = (char *)GPTR(s_adv_str_buf);
    strncpy(dst, text, 127);
    dst[127] = '\0';
    uint32_t arg = s_adv_str_buf;
    adv_guest_call(0x00535fe0u, fe_obj, 0u, 1, &arg);
}

static int adv_find_widget_id(uint32_t self) {
    if (!self) return -1;
    for (int i = 0; i < s_adv_widget_count; i++) {
        if (s_adv_widgets[i].ptr == self) return s_adv_widgets[i].id;
    }
    return -1;
}

static void adv_refresh_widget(uint32_t self, int id) {
    if (!self || !rh_mem_committed(self + 0x2cu, 8)) return;
    uint32_t lbl_obj = MR32(self + 0x2cu);
    uint32_t val_obj = MR32(self + 0x30u);

    char label_buf[64];
    const char *label = "";
    const char *value = "";
    if (id == MOD_WIDGET_BASE) {
        label = "ASI Loader";
        if (s_modloader_cfg_enabled == s_modloader_boot_enabled) {
            value = s_modloader_cfg_enabled ? "On (Beta)" : "Off";
        } else {
            value = s_modloader_cfg_enabled ? "On (Restart)" : "Off (Restart)";
        }
    } else if (id > MOD_WIDGET_BASE) {
        int midx = id - (MOD_WIDGET_BASE + 1);
        if (s_mod_ui_count == 0) {
            label = "scripts/*.asi";
            value = "None found";
        } else if (midx >= 0 && midx < s_mod_ui_count) {
            ModUiEntry *e = &s_mod_ui_entries[midx];
            snprintf(label_buf, sizeof(label_buf), "%.26s", e->name);
            label = label_buf;
            if (!s_modloader_boot_enabled && !e->enabled_cfg && e->builtin) {
                value = "Built-in (Off)";
            } else if (e->enabled_cfg == e->boot_enabled && s_modloader_boot_enabled) {
                value = e->enabled_cfg ? "Active" : "Off";
            } else if (e->enabled_cfg != e->boot_enabled) {
                value = e->enabled_cfg ? "On (Restart)" : "Off (Restart)";
            } else {
                value = e->enabled_cfg ? "On" : "Off";
            }
        } else {
            return;
        }
    } else {
        switch (id) {
            case 0:
                label = "FPS Limit";
                if (s_adv_cfg.fps_limit == 30) value = "30 FPS";
                else if (s_adv_cfg.fps_limit == 60) value = "60 FPS";
                else if (s_adv_cfg.fps_limit == 90) value = "90 FPS";
                else if (s_adv_cfg.fps_limit == 120) value = "120 FPS";
                else value = "Uncapped";
                break;
            case 1:
                label = "Invariant Position";
                if (s_adv_cfg.dxvk_invariant_pos == s_adv_cfg.boot_invariant_pos) {
                    value = s_adv_cfg.dxvk_invariant_pos ? "Safe (On)" : "Fast (Unsafe)";
                } else {
                    value = s_adv_cfg.dxvk_invariant_pos ? "Safe (Restart)" : "Fast (Restart)";
                }
                break;
            default:
                return;
        }
    }

    if (lbl_obj) adv_set_fe_str(lbl_obj, label);
    if (val_obj) adv_set_fe_str(val_obj, value);
}

static void hook_sub_0054ee40(void) {
    uint32_t this_screen = g_p_ecx ? *g_p_ecx : 0u;
    uint32_t esp = g_p_esp ? *g_p_esp : 0u;
    uint32_t widget = (esp >= 0x10000u && rh_mem_committed(esp + 4u, 4)) ? MR32(esp + 4u) : 0u;

    /* Insert "Advanced Options" right before "Default Settings" (vtable 0x007920a0).
     * "Modloader" button is hidden in v1.0.7 (reserved for 1.1.beta). */
    if (this_screen && widget && rh_mem_committed(widget, 4) && MR32(widget) == 0x007920a0u) {
        s_adv_screen_active = 0;
        s_adv_widget_count = 0;
        s_mod_btn_ptr = 0u;
        uint32_t sz = 0x38u;
        uint32_t btn = adv_guest_call(0x00575620u, 0u, 0u, 1, &sz);
        if (btn && rh_mem_committed(btn, 0x38)) {
            uint32_t ctor_args[3] = { this_screen + 0xfcu, this_screen + 0x10cu, 1u };
            adv_guest_call(0x0051dfc0u, btn, 0u, 3, ctor_args);
            MR32(btn) = 0x00792060u; /* PCOCustomizeSettings vtable */
            s_adv_btn_ptr = btn;
            adv_guest_call_direct(s_orig_54ee40, this_screen, 0u, 1, &btn);
        }
    }

    if (s_orig_54ee40) s_orig_54ee40();
}

static void hook_sub_0049b960(void) {
    uint32_t self = g_p_ecx ? *g_p_ecx : 0u;
    if (self != 0u && (self == s_adv_btn_ptr || self == s_mod_btn_ptr)) {
        if (rh_mem_committed(self + 0x2cu, 4)) {
            uint32_t lbl = MR32(self + 0x2cu);
            if (lbl) adv_set_fe_str(lbl, (self == s_mod_btn_ptr) ? "Modloader" : "Advanced Options");
        }
        if (g_p_esp) *g_p_esp += 4u;
        return;
    }
    if (s_orig_49b960) s_orig_49b960();
}

static void hook_sub_0049b930(void) {
    uint32_t self = g_p_ecx ? *g_p_ecx : 0u;
    uint32_t esp = g_p_esp ? *g_p_esp : 0u;
    uint32_t msg = (esp >= 0x10000u && rh_mem_committed(esp + 8u, 4)) ? MR32(esp + 8u) : 0u;
    if (msg == 0x0c407210u) {
        if (self != 0u && self == s_adv_btn_ptr) s_adv_screen_active = 1;
        else if (self != 0u && self == s_mod_btn_ptr) s_adv_screen_active = 2;
        else s_adv_screen_active = 0;
    }
    if (s_orig_49b930) s_orig_49b930();
}

static void hook_sub_004b6510(void) {
    if (!s_adv_screen_active) {
        s_adv_widget_count = 0;
        s_adv_screen_ptr = 0u;
        if (s_orig_4b6510) s_orig_4b6510();
        return;
    }

    uint32_t this_screen = g_p_ecx ? *g_p_ecx : 0u;
    s_adv_screen_ptr = this_screen;
    s_adv_widget_count = 0;

    int ids[ADV_MAX_WIDGETS];
    int n_ids = 0;
    if (s_adv_screen_active == 1) {
        adv_options_load();
        const char *env_fps = getenv("NFSU2_FPS");
        if (env_fps && *env_fps) {
            int f = atoi(env_fps);
            if (f == 0 || f == 30 || f == 60 || f == 90 || f == 120) {
                s_adv_cfg.fps_limit = f;
            }
        }
        for (int id = 0; id < ADV_OPT_COUNT && n_ids < ADV_MAX_WIDGETS; id++) {
            ids[n_ids++] = id;
        }
    } else if (s_adv_screen_active == 2) {
        modloader_load_state(0);
        ids[n_ids++] = MOD_WIDGET_BASE;
        if (s_mod_ui_count == 0) {
            ids[n_ids++] = MOD_WIDGET_BASE + 1;
        } else {
            for (int i = 0; i < s_mod_ui_count && n_ids < ADV_MAX_WIDGETS; i++) {
                ids[n_ids++] = MOD_WIDGET_BASE + 1 + i;
            }
        }
    }

    if (this_screen) {
        for (int k = 0; k < n_ids; k++) {
            uint32_t sz = 0x54u;
            uint32_t w = adv_guest_call(0x00575620u, 0u, 0u, 1, &sz);
            if (!w || !rh_mem_committed(w, 0x54)) break;
            uint32_t ctor_args[5] = {
                this_screen + 0xfcu,
                this_screen + 0x10cu,
                this_screen + 0x114u,
                this_screen + 0x11cu,
                1u
            };
            adv_guest_call(0x0051e230u, w, 0u, 5, ctor_args);
            MR32(w) = 0x00792018u; /* PCOVSync vtable */
            s_adv_widgets[s_adv_widget_count].ptr = w;
            s_adv_widgets[s_adv_widget_count].id = ids[k];
            s_adv_widget_count++;

            uint32_t add_args[2] = { w, 1u };
            adv_guest_call(0x0054ef30u, this_screen, 0u, 2, add_args);
        }

        /* Hide unused PLAYER label as in stock CustomizeDisplay::Build tail */
        uint32_t player_str = 0x00793fc0u;
        uint32_t player_hash = adv_guest_call(0x00505450u, 0u, 0u, 1, &player_str);
        uint32_t find_args[2] = { 0x0078fa8cu, player_hash };
        uint32_t player_obj = adv_guest_call(0x005379c0u, 0u, 0u, 2, find_args);
        if (player_obj) {
            adv_guest_call(0x0050ca00u, 0u, 0u, 1, &player_obj);
        }
    }

    if (g_p_esp) *g_p_esp += 4u;
}

static void hook_sub_0049b8e0(void) {
    uint32_t self = g_p_ecx ? *g_p_ecx : 0u;
    int id = adv_find_widget_id(self);
    if (id < 0) {
        if (s_orig_49b8e0) s_orig_49b8e0();
        return;
    }

    if (id == 0 || id == MOD_WIDGET_BASE) {
        uint32_t hdr_args[2] = { 0x0078fa8cu, 0x42adb44cu };
        uint32_t hdr_obj = adv_guest_call(0x00537a10u, 0u, 0u, 2, hdr_args);
        if (hdr_obj) adv_set_fe_str(hdr_obj, (id == MOD_WIDGET_BASE) ? "Modloader" : "Advanced Options");

        if (s_adv_screen_ptr) {
            uint32_t sb_args[3] = { 8u, (uint32_t)s_adv_widget_count, 1u };
            adv_guest_call(0x00538080u, s_adv_screen_ptr + 0x6cu, 0u, 3, sb_args);
        }
    }

    adv_refresh_widget(self, id);
    if (g_p_esp) *g_p_esp += 4u;
}

static void hook_sub_0049b8a0(void) {
    uint32_t self = g_p_ecx ? *g_p_ecx : 0u;
    int id = adv_find_widget_id(self);
    if (id < 0) {
        if (s_orig_49b8a0) s_orig_49b8a0();
        return;
    }

    uint32_t esp = g_p_esp ? *g_p_esp : 0u;
    uint32_t msg = (esp >= 0x10000u && rh_mem_committed(esp + 8u, 4)) ? MR32(esp + 8u) : 0u;
    int dir = 0;
    if (msg == 0xb5971bf1u || msg == 0x0c407210u) dir = 1;       /* Right / Accept */
    else if (msg == 0x9120409eu) dir = -1;                        /* Left */

    if (dir != 0) {
        if (id == MOD_WIDGET_BASE) {
            s_modloader_cfg_enabled = s_modloader_cfg_enabled ? 0 : 1;
            modloader_save_state();
            adv_refresh_widget(self, id);
        } else if (id > MOD_WIDGET_BASE) {
            int midx = id - (MOD_WIDGET_BASE + 1);
            if (midx >= 0 && midx < s_mod_ui_count) {
                s_mod_ui_entries[midx].enabled_cfg = s_mod_ui_entries[midx].enabled_cfg ? 0 : 1;
                modloader_save_state();
                adv_refresh_widget(self, id);
            }
        } else {
            switch (id) {
                case 0: {
                    static const int kFpsOpts[5] = { 30, 60, 90, 120, 0 };
                    int idx = 1;
                    for (int i = 0; i < 5; i++) {
                        if (kFpsOpts[i] == s_adv_cfg.fps_limit) { idx = i; break; }
                    }
                    idx = (idx + dir + 5) % 5;
                    adv_apply_fps_limit(kFpsOpts[idx]);
                    break;
                }
                case 1:
                    s_adv_cfg.dxvk_invariant_pos = s_adv_cfg.dxvk_invariant_pos ? 0 : 1;
                    break;
                default:
                    break;
            }
            adv_options_save();
            adv_refresh_widget(self, id);
        }
    }

    if (g_p_esp) *g_p_esp += 12u; /* ret 8 */
}

static void compute_aspect_scaled_size(uint32_t disp_w, uint32_t disp_h, uint32_t pct,
                                       uint32_t *out_w, uint32_t *out_h) {
    if (disp_w < 320u || disp_h < 240u) {
        disp_w = 1280u;
        disp_h = 720u;
    }
    uint32_t w = (uint32_t)((((uint64_t)disp_w * pct + 50u) / 100u) & ~1ULL);
    uint32_t h = (uint32_t)((((uint64_t)disp_h * pct + 50u) / 100u) & ~1ULL);
    if (h < 240u) {
        h = 240u;
        w = (uint32_t)((((uint64_t)h * disp_w + disp_h / 2u) / disp_h) & ~1ULL);
    }
    if (w < 320u) {
        w = 320u;
        h = (uint32_t)((((uint64_t)w * disp_h + disp_w / 2u) / disp_w) & ~1ULL);
    }
    if (w > 8192u) {
        w = 8192u;
        h = (uint32_t)((((uint64_t)w * disp_h + disp_w / 2u) / disp_w) & ~1ULL);
    }
    if (h > 8192u) {
        h = 8192u;
        w = (uint32_t)((((uint64_t)h * disp_w + disp_h / 2u) / disp_h) & ~1ULL);
    }
    if (w < 320u) w = 320u;
    if (h < 240u) h = 240u;
    *out_w = w & ~1u;
    *out_h = h & ~1u;
}

static void apply_custom_resolution_slots(void) {
    if (!g_p_mem_base || !*g_p_mem_base || !s_p_guest_render_modes) return;

    uint32_t disp_w = 0, disp_h = 0;
    const char *env_dw = getenv("NFSU2_DISPLAY_WIDTH");
    const char *env_dh = getenv("NFSU2_DISPLAY_HEIGHT");
    if (env_dw) disp_w = (uint32_t)atoi(env_dw);
    if (env_dh) disp_h = (uint32_t)atoi(env_dh);
    if (disp_w < 320u || disp_h < 240u) {
        disp_w = s_p_guest_render_modes[3 * 2];
        disp_h = s_p_guest_render_modes[3 * 2 + 1];
    }
    if (disp_w < 320u || disp_h < 240u) return;

    s_display_w = disp_w;
    s_display_h = disp_h;

    uint32_t init_w = s_p_guest_render_modes[5 * 2];
    uint32_t init_h = s_p_guest_render_modes[5 * 2 + 1];

    uint32_t target_pct = 0;
    const char *env_pct = getenv("NFSU2_RES_PERCENT");
    if (env_pct && *env_pct) target_pct = (uint32_t)atoi(env_pct);
    if (target_pct < 10u || target_pct > 200u) {
        target_pct = (init_w >= 320u) ? ((init_w * 100u + disp_w / 2u) / disp_w) : 75u;
    }

    uint32_t pcts[6] = { 25u, 50u, 75u, 100u, 0u, 0u };
    uint32_t count = 4u;
    int is_base = (target_pct == 25u || target_pct == 50u || target_pct == 75u || target_pct == 100u);
    if (!is_base && target_pct >= 10u && target_pct <= 200u) {
        pcts[4] = target_pct;
        count = 5u;
        for (uint32_t i = 0; i < count; i++) {
            for (uint32_t j = i + 1; j < count; j++) {
                if (pcts[j] < pcts[i]) {
                    uint32_t tmp = pcts[i];
                    pcts[i] = pcts[j];
                    pcts[j] = tmp;
                }
            }
        }
    }

    static const uint32_t label_vas[6] = {
        0x78fa1cu, 0x78fa14u, 0x78fa08u, 0x78f9fcu, 0x78f9f0u, 0x78f9e4u
    };
    static const uint32_t label_caps[6] = { 8u, 8u, 12u, 12u, 12u, 12u };

    uint32_t active_slot = 0;
    int best_diff = 999999;
    for (uint32_t i = 0; i < count; i++) {
        int diff = abs((int)pcts[i] - (int)target_pct);
        if (diff < best_diff) {
            best_diff = diff;
            active_slot = i;
        }
    }

    for (uint32_t i = 0; i < count; i++) {
        uint32_t w = 0, h = 0;
        if (i == active_slot && init_w >= 320u && init_h >= 240u) {
            w = init_w;
            h = init_h;
        } else {
            compute_aspect_scaled_size(disp_w, disp_h, pcts[i], &w, &h);
        }
        s_custom_modes[i].w = w;
        s_custom_modes[i].h = h;
        s_custom_modes[i].pct = pcts[i];

        s_p_guest_render_modes[i * 2] = w;
        s_p_guest_render_modes[i * 2 + 1] = h;

        MR32(0x800538u + i * 4u) = w;
        MR32(0x800550u + i * 4u) = h;
        MR32(0x86e880u + i * 4u) = 1u;

        char buf[16];
        snprintf(buf, sizeof(buf), "%u%%", pcts[i]);
        memset(GPTR(label_vas[i]), 0, label_caps[i]);
        strncpy((char *)GPTR(label_vas[i]), buf, label_caps[i] - 1u);
    }

    for (uint32_t i = count; i < 6u; i++) {
        uint32_t fb_w = (i == 5u && init_w >= 320u) ? init_w : s_custom_modes[count - 1u].w;
        uint32_t fb_h = (i == 5u && init_h >= 240u) ? init_h : s_custom_modes[count - 1u].h;
        s_custom_modes[i].w = fb_w;
        s_custom_modes[i].h = fb_h;
        s_custom_modes[i].pct = 100u;

        s_p_guest_render_modes[i * 2] = fb_w;
        s_p_guest_render_modes[i * 2 + 1] = fb_h;

        /* Zero guest table & availability so 0x5be5b0 never exposes disabled slots (no 1280x720) */
        MR32(0x800538u + i * 4u) = 0u;
        MR32(0x800550u + i * 4u) = 0u;
        MR32(0x86e880u + i * 4u) = 0u;

        memset(GPTR(label_vas[i]), 0, label_caps[i]);
        strncpy((char *)GPTR(label_vas[i]), "100%", label_caps[i] - 1u);
    }

    s_custom_mode_count = count;
    s_res_active_slot = active_slot;
    s_custom_modes_ready = 1;

    __android_log_print(ANDROID_LOG_INFO, "NFSU2-Res",
        "Configured %u native-aspect resolution slots (display=%ux%u active=%u [%u%% %ux%u], removed 1280x720)",
        count, disp_w, disp_h, active_slot,
        s_custom_modes[active_slot].pct,
        s_custom_modes[active_slot].w, s_custom_modes[active_slot].h);
}

static void hook_configureAndroidResolutionModes(void) {
    if (s_orig_configure_res_modes) {
        s_orig_configure_res_modes();
    }
    apply_custom_resolution_slots();
    /* connectGuestRuntime runs 7 boot ABI self-test calls (initial + slots 0..5) right after this. */
    s_boot_selftest_pending = 7;
}

static int hook_nfs_android_resolution(void) {
    if (s_boot_selftest_pending > 0) {
        s_boot_selftest_pending--;
        return s_orig_nfs_android_res ? s_orig_nfs_android_res() : 0;
    }
    if (g_p_mem_base && *g_p_mem_base) {
        if (!s_custom_modes_ready) {
            apply_custom_resolution_slots();
        }
        if (s_custom_modes_ready) {
            if (s_p_first_game_res && *s_p_first_game_res != 0u) {
                *s_p_first_game_res = 0u;
                MR32(0x870d1cu) = s_res_active_slot;
            }
            for (uint32_t i = 0; i < 6u; i++) {
                MR32(0x86e880u + i * 4u) = (i < s_custom_mode_count) ? 1u : 0u;
            }
            if (MR32(0x870d1cu) >= s_custom_mode_count) {
                MR32(0x870d1cu) = s_res_active_slot;
            }
        }
    }
    return s_orig_nfs_android_res ? s_orig_nfs_android_res() : 0;
}

static uint8_t hook_wsi_getDisplayMode(void *monitor, uint32_t mode_num, DxvkWsiMode *mode) {
    if (!s_custom_modes_ready) {
        return s_orig_wsi_get_display_mode ? s_orig_wsi_get_display_mode(monitor, mode_num, mode) : 0u;
    }
    if (monitor != (void *)1 || !mode || mode_num >= s_custom_mode_count) {
        return 0u;
    }
    mode->width = s_custom_modes[mode_num].w;
    mode->height = s_custom_modes[mode_num].h;
    mode->refresh_num = 60000u;
    mode->refresh_den = 1000u;
    mode->bits_per_pixel = 32u;
    mode->interlaced = 0u;
    return 1u;
}

static void hook_nfs_widescreen_set_resolution(unsigned width, unsigned height) {
    if (s_orig_widescreen_set_res) {
        s_orig_widescreen_set_res(width, height);
    }
    if (!s_lib_base || !g_p_mem_base || !*g_p_mem_base || !width || !height) return;

    uint8_t ws_enabled = *(uint8_t *)(s_lib_base + 0x97f7300);
    if (!ws_enabled) return;

    float cur_aspect = (float)width / (float)height;
    float target_aspect = (s_display_w >= 320u && s_display_h >= 240u)
        ? ((float)s_display_w / (float)s_display_h)
        : cur_aspect;

    /* Clamp .dat edge-anchor shift (s_hud_offset) to the 16:9 safe area (max 106.67)
     * so ultrawide 20:9/21:9/22:9 screens do not push Drag HUD, tachometer, N2O,
     * minimap, or leaderboard panels past FEng's 640-unit culling bounds. */
    float safe_aspect = target_aspect > (16.0f / 9.0f) ? (16.0f / 9.0f) : target_aspect;
    float safe_hud_offset = 240.0f * safe_aspect - 320.0f;
    if (safe_hud_offset < 0.0f) safe_hud_offset = 0.0f;

    if (fabsf(cur_aspect - target_aspect) > 0.03f) {
        float hud_scale_x = 2.0f / (target_aspect * 480.0f);
        float hud_pos_x = target_aspect * 240.0f;
        float dyno_x = 79.0f + ((480.0f * target_aspect) - 640.0f) * 0.5f;

        *(float *)(s_lib_base + 0x97e64bc) = target_aspect;
        *(float *)(s_lib_base + 0x97e64c0) = hud_pos_x;

        MRF32(0x0079ac10u) = hud_scale_x;
        MRF32(0x00797d50u) = hud_pos_x;
        MRF32(0x00797d58u) = hud_pos_x * 2.0f;
        MRF32(0x007fa3c0u) = dyno_x;
        MRF32(0x007fa3c4u) = 60.0f;
    }

    *(float *)(s_lib_base + 0x97f7304) = safe_hud_offset;
}

/* =========================================================================
 * Online News HTTP & Virtual Switch LAN UDP Interceptor (GOT hooks on
 * libnfsu2_android.so libc sockets)
 * - Intercepts EA ProtoHTTP news/TOS requests and serves GameActivity news.
 * - Tunnels guest AF_INET/SOCK_DGRAM traffic to/from 10.77.x.y (and LAN
 *   broadcasts when VirtualSwitch is connected) through VirtualSwitchClient.
 * ========================================================================= */
typedef int (*lib_socket_fn)(int domain, int type, int protocol);
typedef int (*lib_bind_fn)(int fd, const struct sockaddr *addr, socklen_t addrlen);
typedef int (*lib_connect_fn)(int fd, const struct sockaddr *addr, socklen_t addrlen);
typedef ssize_t (*lib_sendto_fn)(int fd, const void *buf, size_t len, int flags,
                                 const struct sockaddr *dest_addr, socklen_t addrlen);
typedef ssize_t (*lib_recvfrom_fn)(int fd, void *buf, size_t len, int flags,
                                   struct sockaddr *src_addr, socklen_t *addrlen);
typedef int (*lib_poll_fn)(struct pollfd *fds, nfds_t nfds, int timeout);
typedef int (*lib_ioctl_fn)(int fd, int request, void *argp);
typedef int (*lib_getsockname_fn)(int fd, struct sockaddr *addr, socklen_t *addrlen);
typedef int (*lib_close_fn)(int fd);

static lib_socket_fn      s_orig_lib_socket      = NULL;
static lib_bind_fn        s_orig_lib_bind        = NULL;
static lib_connect_fn     s_orig_lib_connect     = NULL;
static lib_sendto_fn      s_orig_lib_sendto      = NULL;
static lib_recvfrom_fn    s_orig_lib_recvfrom    = NULL;
static lib_poll_fn        s_orig_lib_poll        = NULL;
static lib_ioctl_fn       s_orig_lib_ioctl       = NULL;
static lib_getsockname_fn s_orig_lib_getsockname = NULL;
static lib_close_fn       s_orig_lib_close       = NULL;

#define HTTP_NEWS_MAX_SLOTS 32
typedef struct {
    int    fd;
    int    peer_fd;
    int    responded;
    size_t req_len;
    char   req_buf[1024];
} HttpNewsSlot;

static HttpNewsSlot    s_http_news_slots[HTTP_NEWS_MAX_SLOTS];
static pthread_mutex_t s_http_news_mu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int     s_http_news_active = 0;

#define LAN_UDP_MAX_SOCKS 64
#define LAN_UDP_RX_CAP    128
#define LAN_UDP_PKT_MAX   1600

typedef struct {
    uint32_t src_vip;
    uint16_t src_port;
    uint16_t len;
    uint8_t  data[LAN_UDP_PKT_MAX];
} LanUdpPkt;

typedef struct {
    int       used;
    int       fd;
    uint16_t  local_port;
    uint32_t  bound_vip;
    uint32_t  peer_vip;
    uint16_t  peer_port;
    int       q_head;
    int       q_tail;
    int       q_count;
    LanUdpPkt q[LAN_UDP_RX_CAP];
} LanUdpSock;

static LanUdpSock      s_lan_socks[LAN_UDP_MAX_SOCKS];
static pthread_mutex_t s_lan_mu = PTHREAD_MUTEX_INITIALIZER;
static int             s_lan_wake_fd = -1;
static uint16_t        s_lan_wake_port = 0;

static inline int lan_is_virtual_dst(uint32_t ip_h, uint16_t dport) {
    if (dport == 47210u || dport == 47211u || dport == 9999u) return 0;
    if ((ip_h & 0xFFFF0000u) == 0x0A4D0000u) return 1;
    if (ip_h == 0xFFFFFFFFu && atomic_load_explicit(&g_switch_connected, memory_order_acquire)) return 1;
    return 0;
}

static void lan_ensure_wake_fd_locked(void) {
    if (s_lan_wake_fd >= 0) return;
    int wfd = s_orig_lib_socket
        ? s_orig_lib_socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)
        : socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (wfd < 0) return;

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    int rc = s_orig_lib_bind
        ? s_orig_lib_bind(wfd, (struct sockaddr *)&sa, sizeof sa)
        : bind(wfd, (struct sockaddr *)&sa, sizeof sa);
    if (rc == 0) {
        socklen_t al = sizeof sa;
        int g = s_orig_lib_getsockname
            ? s_orig_lib_getsockname(wfd, (struct sockaddr *)&sa, &al)
            : getsockname(wfd, (struct sockaddr *)&sa, &al);
        if (g == 0) {
            s_lan_wake_port = ntohs(sa.sin_port);
        }
        s_lan_wake_fd = wfd;
    } else {
        if (s_orig_lib_close) s_orig_lib_close(wfd);
        else close(wfd);
    }
}

static LanUdpSock *lan_find_by_fd_locked(int fd) {
    if (fd < 0) return NULL;
    for (int i = 0; i < LAN_UDP_MAX_SOCKS; i++) {
        if (s_lan_socks[i].used && s_lan_socks[i].fd == fd) {
            return &s_lan_socks[i];
        }
    }
    return NULL;
}

static LanUdpSock *lan_find_by_port_locked(uint16_t dport) {
    if (dport == 0) return NULL;
    for (int i = 0; i < LAN_UDP_MAX_SOCKS; i++) {
        if (s_lan_socks[i].used && s_lan_socks[i].local_port == dport) {
            return &s_lan_socks[i];
        }
    }
    return NULL;
}

static void lan_send_wake_locked(uint16_t dport) {
    if (dport == 0) return;
    lan_ensure_wake_fd_locked();
    if (s_lan_wake_fd < 0) return;
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof dst);
    dst.sin_family = AF_INET;
    dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    dst.sin_port = htons(dport);
    uint8_t wake = 'W';
    if (s_orig_lib_sendto) {
        s_orig_lib_sendto(s_lan_wake_fd, &wake, 1, MSG_DONTWAIT, (struct sockaddr *)&dst, sizeof dst);
    } else {
        sendto(s_lan_wake_fd, &wake, 1, MSG_DONTWAIT, (struct sockaddr *)&dst, sizeof dst);
    }
}

static void lan_drain_wake_locked(int fd) {
    char tmp[16];
    if (s_orig_lib_recvfrom) {
        s_orig_lib_recvfrom(fd, tmp, sizeof tmp, MSG_DONTWAIT, NULL, NULL);
    } else {
        recvfrom(fd, tmp, sizeof tmp, MSG_DONTWAIT, NULL, NULL);
    }
}

static uint16_t lan_query_local_port(int fd) {
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    socklen_t sl = sizeof sa;
    int rc = s_orig_lib_getsockname
        ? s_orig_lib_getsockname(fd, (struct sockaddr *)&sa, &sl)
        : getsockname(fd, (struct sockaddr *)&sa, &sl);
    if (rc == 0 && sa.sin_family == AF_INET) {
        return ntohs(sa.sin_port);
    }
    return 0;
}

static void lan_notify_java_bind(uint16_t port) {
    if (port == 0 || port == 47210u || port == 47211u || port == 9999u) return;
    if (!g_jvm || !g_client_class) return;
    JNIEnv *env = NULL;
    int attached = 0;
    jint res = (*g_jvm)->GetEnv(g_jvm, (void **)&env, JNI_VERSION_1_6);
    if (res == JNI_EDETACHED) {
        if ((*g_jvm)->AttachCurrentThread(g_jvm, &env, NULL) == 0) attached = 1;
        else env = NULL;
    } else if (res != JNI_OK) {
        env = NULL;
    }
    if (!env) return;
    if (!g_mid_on_lan_udp_bind) {
        g_mid_on_lan_udp_bind = (*env)->GetStaticMethodID(env, g_client_class, "onNativeLanUdpBind", "(I)V");
        if ((*env)->ExceptionCheck(env)) {
            (*env)->ExceptionClear(env);
            g_mid_on_lan_udp_bind = NULL;
        }
    }
    if (g_mid_on_lan_udp_bind) {
        (*env)->CallStaticVoidMethod(env, g_client_class, g_mid_on_lan_udp_bind, (jint)port);
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    }
    if (attached) (*g_jvm)->DetachCurrentThread(g_jvm);
}

static void lan_udp_send_to_java(uint32_t dst_vip, uint16_t sport, uint16_t dport,
                                 const void *buf, size_t len) {
    if (!g_jvm || !g_client_class || !buf || len == 0) return;
    JNIEnv *env = NULL;
    int attached = 0;
    jint res = (*g_jvm)->GetEnv(g_jvm, (void **)&env, JNI_VERSION_1_6);
    if (res == JNI_EDETACHED) {
        if ((*g_jvm)->AttachCurrentThread(g_jvm, &env, NULL) == 0) attached = 1;
        else env = NULL;
    } else if (res != JNI_OK) {
        env = NULL;
    }
    if (!env) return;
    if (!g_mid_on_lan_udp_send) {
        g_mid_on_lan_udp_send = (*env)->GetStaticMethodID(env, g_client_class, "onNativeLanUdpSend", "(III[B)V");
        if ((*env)->ExceptionCheck(env)) {
            (*env)->ExceptionClear(env);
            g_mid_on_lan_udp_send = NULL;
        }
    }
    if (g_mid_on_lan_udp_send) {
        jsize jlen = (jsize)(len > 65535u ? 65535u : len);
        jbyteArray jData = (*env)->NewByteArray(env, jlen);
        if (jData) {
            (*env)->SetByteArrayRegion(env, jData, 0, jlen, (const jbyte *)buf);
            (*env)->CallStaticVoidMethod(env, g_client_class, g_mid_on_lan_udp_send,
                                         (jint)dst_vip, (jint)sport, (jint)dport, jData);
            if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
            (*env)->DeleteLocalRef(env, jData);
        }
    }
    if (attached) (*g_jvm)->DetachCurrentThread(g_jvm);
}

static void lan_enqueue_rx(uint32_t src_vip, uint16_t sport, uint16_t dport,
                           const uint8_t *data, size_t len) {
    if (!data || len == 0 || len > LAN_UDP_PKT_MAX || dport == 0) return;
    pthread_mutex_lock(&s_lan_mu);
    LanUdpSock *s = lan_find_by_port_locked(dport);
    if (s) {
        if (s->q_count >= LAN_UDP_RX_CAP) {
            s->q_head = (s->q_head + 1) % LAN_UDP_RX_CAP;
            s->q_count--;
            lan_drain_wake_locked(s->fd);
        }
        LanUdpPkt *pkt = &s->q[s->q_tail];
        pkt->src_vip = src_vip;
        pkt->src_port = sport;
        pkt->len = (uint16_t)len;
        memcpy(pkt->data, data, len);
        s->q_tail = (s->q_tail + 1) % LAN_UDP_RX_CAP;
        s->q_count++;
        lan_send_wake_locked(s->local_port);
    }
    pthread_mutex_unlock(&s_lan_mu);
}

static char *news_fetch_from_java(void) {
    static const char kFallbackNews[] =
        " %{START CMD=news TITLE=\"NFSU2 Revived Core\" BTN1=\"OK\" BTN1-GOTO=\"$exit=0\" %}\r\n"
        "Welcome to Need for Speed Underground 2 Revived.\r\n\r\n"
        "See you on the streets of Bayview.\r\n"
        "%{%}\r\n";

    if (g_jvm && g_game_activity_class && g_mid_fetch_news) {
        JNIEnv *env = NULL;
        int attached = 0;
        jint env_res = (*g_jvm)->GetEnv(g_jvm, (void **)&env, JNI_VERSION_1_6);
        if (env_res == JNI_EDETACHED) {
            if ((*g_jvm)->AttachCurrentThread(g_jvm, &env, NULL) == 0) {
                attached = 1;
            } else {
                env = NULL;
            }
        } else if (env_res != JNI_OK) {
            env = NULL;
        }
        if (env) {
            jstring jstr = (jstring)(*env)->CallStaticObjectMethod(env, g_game_activity_class, g_mid_fetch_news);
            if ((*env)->ExceptionCheck(env)) {
                (*env)->ExceptionClear(env);
                jstr = NULL;
            }
            if (jstr) {
                const char *utf = (*env)->GetStringUTFChars(env, jstr, NULL);
                char *copy = NULL;
                if (utf && utf[0] != '\0') {
                    size_t slen = strlen(utf);
                    copy = (char *)malloc(slen + 1u);
                    if (copy) memcpy(copy, utf, slen + 1u);
                }
                if (utf) (*env)->ReleaseStringUTFChars(env, jstr, utf);
                (*env)->DeleteLocalRef(env, jstr);
                if (attached) (*g_jvm)->DetachCurrentThread(g_jvm);
                if (copy) return copy;
            } else if (attached) {
                (*g_jvm)->DetachCurrentThread(g_jvm);
            }
        }
    }

    char *fb = (char *)malloc(sizeof(kFallbackNews));
    if (fb) memcpy(fb, kFallbackNews, sizeof(kFallbackNews));
    return fb;
}

static int hook_lib_socket(int domain, int type, int protocol) {
    int fd = s_orig_lib_socket
        ? s_orig_lib_socket(domain, type, protocol)
        : socket(domain, type, protocol);
    if (fd >= 0 && domain == AF_INET && (type & 0x0f) == SOCK_DGRAM) {
        pthread_mutex_lock(&s_lan_mu);
        LanUdpSock *slot = lan_find_by_fd_locked(fd);
        if (!slot) {
            for (int i = 0; i < LAN_UDP_MAX_SOCKS; i++) {
                if (!s_lan_socks[i].used) {
                    slot = &s_lan_socks[i];
                    break;
                }
            }
        }
        if (slot) {
            memset(slot, 0, sizeof *slot);
            slot->used = 1;
            slot->fd = fd;
        }
        pthread_mutex_unlock(&s_lan_mu);
    }
    return fd;
}

static int hook_lib_bind(int fd, const struct sockaddr *addr, socklen_t addrlen) {
    struct sockaddr_in rewritten;
    const struct sockaddr *use_addr = addr;
    socklen_t use_len = addrlen;
    uint32_t req_ip = 0;
    uint16_t req_port = 0;
    int is_udp_inet = 0;

    if (fd >= 0 && addr && addrlen >= (socklen_t)sizeof(struct sockaddr_in) &&
        addr->sa_family == AF_INET) {
        pthread_mutex_lock(&s_lan_mu);
        LanUdpSock *slot = lan_find_by_fd_locked(fd);
        is_udp_inet = (slot != NULL);
        pthread_mutex_unlock(&s_lan_mu);

        if (is_udp_inet) {
            const struct sockaddr_in *in = (const struct sockaddr_in *)addr;
            req_ip = ntohl(in->sin_addr.s_addr);
            req_port = ntohs(in->sin_port);
            int sw = atomic_load_explicit(&g_switch_connected, memory_order_acquire);
            if ((req_ip & 0xFFFF0000u) == 0x0A4D0000u ||
                (sw && req_port != 47210u && req_port != 47211u)) {
                memset(&rewritten, 0, sizeof rewritten);
                rewritten.sin_family = AF_INET;
                rewritten.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                rewritten.sin_port = in->sin_port;
                int reuse = 1;
                setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof reuse);
                use_addr = (const struct sockaddr *)&rewritten;
                use_len = (socklen_t)sizeof rewritten;
            }
        }
    }

    int rc = s_orig_lib_bind
        ? s_orig_lib_bind(fd, use_addr, use_len)
        : bind(fd, use_addr, use_len);

    if (rc == 0 && is_udp_inet) {
        uint16_t actual_port = lan_query_local_port(fd);
        if (actual_port == 0) actual_port = req_port;
        pthread_mutex_lock(&s_lan_mu);
        LanUdpSock *slot = lan_find_by_fd_locked(fd);
        if (slot) {
            slot->local_port = actual_port;
            if ((req_ip & 0xFFFF0000u) == 0x0A4D0000u) {
                slot->bound_vip = req_ip;
            }
        }
        pthread_mutex_unlock(&s_lan_mu);
        lan_notify_java_bind(actual_port);
    }
    return rc;
}

static int hook_lib_connect(int fd, const struct sockaddr *addr, socklen_t addrlen) {
    if (fd >= 0 && addr && addr->sa_family == AF_UNSPEC) {
        pthread_mutex_lock(&s_lan_mu);
        LanUdpSock *slot = lan_find_by_fd_locked(fd);
        if (slot) {
            slot->peer_vip = 0;
            slot->peer_port = 0;
        }
        pthread_mutex_unlock(&s_lan_mu);
    }
    if (fd > 0 && addr && addrlen >= (socklen_t)sizeof(struct sockaddr_in) &&
        addr->sa_family == AF_INET) {
        const struct sockaddr_in *in = (const struct sockaddr_in *)addr;
        uint32_t ip_h = ntohl(in->sin_addr.s_addr);
        uint16_t port = ntohs(in->sin_port);

        if (lan_is_virtual_dst(ip_h, port)) {
            int handled_udp = 0;
            uint16_t need_notify = 0;
            pthread_mutex_lock(&s_lan_mu);
            LanUdpSock *slot = lan_find_by_fd_locked(fd);
            if (slot) {
                if (slot->local_port == 0) {
                    struct sockaddr_in lo;
                    memset(&lo, 0, sizeof lo);
                    lo.sin_family = AF_INET;
                    lo.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                    lo.sin_port = 0;
                    int brc = s_orig_lib_bind
                        ? s_orig_lib_bind(fd, (struct sockaddr *)&lo, sizeof lo)
                        : bind(fd, (struct sockaddr *)&lo, sizeof lo);
                    if (brc == 0) {
                        slot->local_port = lan_query_local_port(fd);
                        need_notify = slot->local_port;
                    }
                }
                slot->peer_vip = ip_h;
                slot->peer_port = port;
                handled_udp = 1;
            }
            pthread_mutex_unlock(&s_lan_mu);
            if (need_notify) lan_notify_java_bind(need_notify);
            if (handled_udp) {
                errno = 0;
                return 0;
            }
        }

        if (port == 80u || port == 8080u || port == 3000u || port == 9900u) {
            int stype = 0;
            socklen_t sl = (socklen_t)sizeof(stype);
            if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &stype, &sl) == 0 && stype == SOCK_STREAM) {
                int pair[2] = { -1, -1 };
                if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, pair) == 0) {
                    int buf_sz = 262144;
                    setsockopt(pair[0], SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof(buf_sz));
                    setsockopt(pair[0], SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof(buf_sz));
                    setsockopt(pair[1], SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof(buf_sz));
                    setsockopt(pair[1], SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof(buf_sz));

                    if (dup2(pair[0], fd) == fd) {
                        fcntl(fd, F_SETFD, FD_CLOEXEC);
                        if (s_orig_lib_close) s_orig_lib_close(pair[0]);
                        else close(pair[0]);

                        int old_peer = -1;
                        pthread_mutex_lock(&s_http_news_mu);
                        int free_idx = -1;
                        for (int i = 0; i < HTTP_NEWS_MAX_SLOTS; i++) {
                            if (s_http_news_slots[i].fd == fd) {
                                old_peer = s_http_news_slots[i].peer_fd;
                                free_idx = i;
                                break;
                            }
                            if (s_http_news_slots[i].fd <= 0 && free_idx < 0) {
                                free_idx = i;
                            }
                        }
                        if (free_idx >= 0) {
                            int was_empty = (s_http_news_slots[free_idx].fd <= 0);
                            s_http_news_slots[free_idx].fd = fd;
                            s_http_news_slots[free_idx].peer_fd = pair[1];
                            s_http_news_slots[free_idx].responded = 0;
                            s_http_news_slots[free_idx].req_len = 0;
                            s_http_news_slots[free_idx].req_buf[0] = '\0';
                            if (was_empty) atomic_fetch_add(&s_http_news_active, 1);
                            pthread_mutex_unlock(&s_http_news_mu);

                            if (old_peer >= 0) {
                                if (s_orig_lib_close) s_orig_lib_close(old_peer);
                                else close(old_peer);
                            }

                            char ip_txt[INET_ADDRSTRLEN] = {0};
                            inet_ntop(AF_INET, &in->sin_addr, ip_txt, sizeof(ip_txt));
                            __android_log_print(ANDROID_LOG_INFO, "NFSU2-News",
                                "Intercepted HTTP connect on fd=%d (%s:%u) -> local news socketpair",
                                fd, ip_txt, (unsigned)port);
                            errno = 0;
                            return 0;
                        }
                        pthread_mutex_unlock(&s_http_news_mu);
                        if (s_orig_lib_close) s_orig_lib_close(pair[1]);
                        else close(pair[1]);
                    } else {
                        if (s_orig_lib_close) {
                            s_orig_lib_close(pair[0]);
                            s_orig_lib_close(pair[1]);
                        } else {
                            close(pair[0]);
                            close(pair[1]);
                        }
                    }
                }
            }
        }
    }
    return s_orig_lib_connect ? s_orig_lib_connect(fd, addr, addrlen) : connect(fd, addr, addrlen);
}

static ssize_t hook_lib_sendto(int fd, const void *buf, size_t len, int flags,
                               const struct sockaddr *dest_addr, socklen_t addrlen) {
    if (atomic_load_explicit(&s_http_news_active, memory_order_relaxed) > 0 && fd >= 0) {
        int is_http = 0;
        int do_respond = 0;
        int peer_fd = -1;
        char req_copy[1024];
        req_copy[0] = '\0';

        pthread_mutex_lock(&s_http_news_mu);
        for (int i = 0; i < HTTP_NEWS_MAX_SLOTS; i++) {
            if (s_http_news_slots[i].fd == fd) {
                is_http = 1;
                if (!s_http_news_slots[i].responded) {
                    if (buf && len > 0) {
                        size_t avail = sizeof(s_http_news_slots[i].req_buf) - 1u - s_http_news_slots[i].req_len;
                        size_t copy_n = (len < avail) ? len : avail;
                        if (copy_n > 0) {
                            memcpy(s_http_news_slots[i].req_buf + s_http_news_slots[i].req_len, buf, copy_n);
                            s_http_news_slots[i].req_len += copy_n;
                            s_http_news_slots[i].req_buf[s_http_news_slots[i].req_len] = '\0';
                        }
                    }
                    if (strstr(s_http_news_slots[i].req_buf, "\r\n\r\n") != NULL ||
                        strstr(s_http_news_slots[i].req_buf, "\n\n") != NULL ||
                        s_http_news_slots[i].req_len >= sizeof(s_http_news_slots[i].req_buf) - 1u) {
                        s_http_news_slots[i].responded = 1;
                        peer_fd = s_http_news_slots[i].peer_fd;
                        memcpy(req_copy, s_http_news_slots[i].req_buf, s_http_news_slots[i].req_len + 1u);
                        do_respond = 1;
                    }
                }
                break;
            }
        }
        pthread_mutex_unlock(&s_http_news_mu);

        if (is_http) {
            if (do_respond && peer_fd >= 0) {
                int is_head = (strncmp(req_copy, "HEAD ", 5) == 0);
                char first_line[256];
                size_t fl = 0;
                while (fl + 1u < sizeof(first_line) && req_copy[fl] != '\0' &&
                       req_copy[fl] != '\r' && req_copy[fl] != '\n') {
                    first_line[fl] = req_copy[fl];
                    fl++;
                }
                first_line[fl] = '\0';

                int is_tos = (strcasestr(first_line, "/tos") != NULL);
                char *payload = NULL;
                if (is_tos) {
                    static const char kTosPage[] =
                        " %{START CMD=news TITLE=\"Terms of Service\" BTN1=\"OK\" BTN1-GOTO=\"$exit=0\" %}\r\n"
                        "Play fair and respect other racers in the lobby and free roam.\r\n"
                        "%{%}\r\n";
                    payload = (char *)malloc(sizeof(kTosPage));
                    if (payload) memcpy(payload, kTosPage, sizeof(kTosPage));
                } else {
                    payload = news_fetch_from_java();
                }

                if (payload) {
                    size_t body_len = strlen(payload);
                    char header[384];
                    int hlen = snprintf(header, sizeof(header),
                        "HTTP/1.0 200 OK\r\n"
                        "Server: Apache\r\n"
                        "Content-Type: text/plain; charset=utf-8\r\n"
                        "Content-Length: %zu\r\n"
                        "Connection: close\r\n\r\n",
                        body_len);
                    if (hlen > 0) {
                        size_t total_len = (size_t)hlen + (is_head ? 0u : body_len);
                        char *resp = (char *)malloc(total_len);
                        if (resp) {
                            memcpy(resp, header, (size_t)hlen);
                            if (!is_head && body_len > 0) {
                                memcpy(resp + hlen, payload, body_len);
                            }
                            size_t off = 0;
                            while (off < total_len) {
                                ssize_t w = s_orig_lib_sendto
                                    ? s_orig_lib_sendto(peer_fd, resp + off, total_len - off, MSG_NOSIGNAL, NULL, 0)
                                    : sendto(peer_fd, resp + off, total_len - off, MSG_NOSIGNAL, NULL, 0);
                                if (w > 0) {
                                    off += (size_t)w;
                                } else if (w < 0 && errno == EINTR) {
                                    continue;
                                } else {
                                    break;
                                }
                            }
                            free(resp);
                        }
                    }
                    shutdown(peer_fd, SHUT_WR);
                    __android_log_print(ANDROID_LOG_INFO, "NFSU2-News",
                        "Served %s payload (%zu bytes) for [%s]",
                        is_tos ? "TOS" : "custom news", body_len, first_line);
                    free(payload);
                }
            }
            return (ssize_t)len;
        }
    }
    if (fd >= 0 && buf && len > 0) {
        uint32_t dst_vip = 0;
        uint16_t dport = 0;
        if (dest_addr && addrlen >= (socklen_t)sizeof(struct sockaddr_in) &&
            dest_addr->sa_family == AF_INET) {
            const struct sockaddr_in *in = (const struct sockaddr_in *)dest_addr;
            dst_vip = ntohl(in->sin_addr.s_addr);
            dport = ntohs(in->sin_port);
        }

        int is_lan_udp = 0;
        uint16_t sport = 0;
        uint16_t bound_new = 0;

        pthread_mutex_lock(&s_lan_mu);
        LanUdpSock *slot = lan_find_by_fd_locked(fd);
        if (slot) {
            if (dst_vip == 0) {
                dst_vip = slot->peer_vip;
                dport = slot->peer_port;
            }
            if (dport != 0 && lan_is_virtual_dst(dst_vip, dport)) {
                is_lan_udp = 1;
                if (slot->local_port == 0) {
                    struct sockaddr_in lo;
                    memset(&lo, 0, sizeof lo);
                    lo.sin_family = AF_INET;
                    lo.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                    lo.sin_port = 0;
                    int brc = s_orig_lib_bind
                        ? s_orig_lib_bind(fd, (struct sockaddr *)&lo, sizeof lo)
                        : bind(fd, (struct sockaddr *)&lo, sizeof lo);
                    if (brc == 0) {
                        slot->local_port = lan_query_local_port(fd);
                        bound_new = slot->local_port;
                    }
                }
                sport = slot->local_port;
            }
        }
        pthread_mutex_unlock(&s_lan_mu);

        if (bound_new) lan_notify_java_bind(bound_new);

        if (is_lan_udp) {
            if (!sport) sport = dport;
            uint32_t my_vip = atomic_load_explicit(&g_switch_vip, memory_order_acquire);
            if (my_vip != 0 && dst_vip == my_vip) {
                lan_enqueue_rx(my_vip, sport, dport, (const uint8_t *)buf, len);
            } else {
                lan_udp_send_to_java(dst_vip, sport, dport, buf, len);
            }
            errno = 0;
            return (ssize_t)len;
        }
    }
    return s_orig_lib_sendto
        ? s_orig_lib_sendto(fd, buf, len, flags, dest_addr, addrlen)
        : sendto(fd, buf, len, flags, dest_addr, addrlen);
}

static ssize_t hook_lib_recvfrom(int fd, void *buf, size_t len, int flags,
                                 struct sockaddr *src_addr, socklen_t *addrlen) {
    if (fd >= 0) {
        pthread_mutex_lock(&s_lan_mu);
        LanUdpSock *slot = lan_find_by_fd_locked(fd);
        if (slot && slot->q_count > 0) {
            LanUdpPkt *pkt = &slot->q[slot->q_head];
            size_t full_len = pkt->len;
            size_t copy_n = (len < full_len) ? len : full_len;
            if (buf && copy_n > 0) {
                memcpy(buf, pkt->data, copy_n);
            }
            if (src_addr && addrlen && *addrlen >= (socklen_t)sizeof(struct sockaddr_in)) {
                struct sockaddr_in *out_in = (struct sockaddr_in *)src_addr;
                memset(out_in, 0, sizeof *out_in);
                out_in->sin_family = AF_INET;
                out_in->sin_port = htons(pkt->src_port);
                out_in->sin_addr.s_addr = htonl(pkt->src_vip);
                *addrlen = (socklen_t)sizeof(struct sockaddr_in);
            }
            if (!(flags & MSG_PEEK)) {
                slot->q_head = (slot->q_head + 1) % LAN_UDP_RX_CAP;
                slot->q_count--;
                lan_drain_wake_locked(fd);
            }
            pthread_mutex_unlock(&s_lan_mu);
            errno = 0;
            return (ssize_t)((flags & MSG_TRUNC) ? full_len : copy_n);
        }
        pthread_mutex_unlock(&s_lan_mu);
    }

    for (;;) {
        struct sockaddr_in peek_from;
        socklen_t peek_fl = (socklen_t)sizeof peek_from;
        struct sockaddr *use_sa = src_addr ? src_addr : (struct sockaddr *)&peek_from;
        socklen_t *use_sl = addrlen ? addrlen : &peek_fl;
        socklen_t saved_sl = *use_sl;
        ssize_t n = s_orig_lib_recvfrom
            ? s_orig_lib_recvfrom(fd, buf, len, flags, use_sa, use_sl)
            : recvfrom(fd, buf, len, flags, use_sa, use_sl);
        if (n == 1 && use_sa->sa_family == AF_INET && s_lan_wake_port != 0) {
            const struct sockaddr_in *in = (const struct sockaddr_in *)use_sa;
            if (in->sin_addr.s_addr == htonl(INADDR_LOOPBACK) &&
                in->sin_port == htons(s_lan_wake_port)) {
                *use_sl = saved_sl;
                continue;
            }
        }
        return n;
    }
}

static int hook_lib_poll(struct pollfd *fds, nfds_t nfds, int timeout) {
    if (fds && nfds > 0) {
        int ready = 0;
        pthread_mutex_lock(&s_lan_mu);
        for (nfds_t i = 0; i < nfds; i++) {
            fds[i].revents = 0;
            if (fds[i].fd >= 0 && (fds[i].events & POLLIN)) {
                LanUdpSock *s = lan_find_by_fd_locked(fds[i].fd);
                if (s && s->q_count > 0) {
                    fds[i].revents |= POLLIN;
                    ready++;
                }
            }
        }
        pthread_mutex_unlock(&s_lan_mu);
        if (ready > 0) return ready;
    }

    int rc = s_orig_lib_poll ? s_orig_lib_poll(fds, nfds, timeout) : poll(fds, nfds, timeout);
    if (rc >= 0 && fds && nfds > 0) {
        pthread_mutex_lock(&s_lan_mu);
        for (nfds_t i = 0; i < nfds; i++) {
            if (fds[i].fd >= 0 && (fds[i].events & POLLIN)) {
                LanUdpSock *s = lan_find_by_fd_locked(fds[i].fd);
                if (s && s->q_count > 0 && !(fds[i].revents & POLLIN)) {
                    fds[i].revents |= POLLIN;
                    rc++;
                }
            }
        }
        pthread_mutex_unlock(&s_lan_mu);
    }
    return rc;
}

static int hook_lib_ioctl(int fd, int request, ...) {
    va_list ap;
    va_start(ap, request);
    void *argp = va_arg(ap, void *);
    va_end(ap);

    if (fd >= 0 && ((unsigned int)request == (unsigned int)FIONREAD) && argp) {
        pthread_mutex_lock(&s_lan_mu);
        LanUdpSock *slot = lan_find_by_fd_locked(fd);
        if (slot && slot->q_count > 0) {
            *(int *)argp = (int)slot->q[slot->q_head].len;
            pthread_mutex_unlock(&s_lan_mu);
            errno = 0;
            return 0;
        }
        pthread_mutex_unlock(&s_lan_mu);
    }
    return s_orig_lib_ioctl
        ? s_orig_lib_ioctl(fd, request, argp)
        : ioctl(fd, request, argp);
}

static int hook_lib_getsockname(int fd, struct sockaddr *addr, socklen_t *addrlen) {
    int rc = s_orig_lib_getsockname
        ? s_orig_lib_getsockname(fd, addr, addrlen)
        : getsockname(fd, addr, addrlen);
    if (rc == 0 && fd >= 0 && addr && addrlen &&
        *addrlen >= (socklen_t)sizeof(struct sockaddr_in) &&
        addr->sa_family == AF_INET) {
        uint32_t my_vip = atomic_load_explicit(&g_switch_vip, memory_order_acquire);
        int sw = atomic_load_explicit(&g_switch_connected, memory_order_acquire);
        pthread_mutex_lock(&s_lan_mu);
        LanUdpSock *slot = lan_find_by_fd_locked(fd);
        if (slot) {
            struct sockaddr_in *in = (struct sockaddr_in *)addr;
            if (slot->bound_vip != 0) {
                in->sin_addr.s_addr = htonl(slot->bound_vip);
            } else if (sw && my_vip != 0 &&
                       (in->sin_addr.s_addr == 0 || in->sin_addr.s_addr == htonl(INADDR_LOOPBACK))) {
                in->sin_addr.s_addr = htonl(my_vip);
            }
            if (slot->local_port != 0) {
                in->sin_port = htons(slot->local_port);
            }
        }
        pthread_mutex_unlock(&s_lan_mu);
    }
    return rc;
}

static int hook_lib_close(int fd) {
    if (fd >= 0) {
        pthread_mutex_lock(&s_lan_mu);
        LanUdpSock *slot = lan_find_by_fd_locked(fd);
        if (slot) {
            memset(slot, 0, sizeof *slot);
        }
        pthread_mutex_unlock(&s_lan_mu);
    }
    if (atomic_load_explicit(&s_http_news_active, memory_order_relaxed) > 0 && fd >= 0) {
        int peer_fd = -1;
        pthread_mutex_lock(&s_http_news_mu);
        for (int i = 0; i < HTTP_NEWS_MAX_SLOTS; i++) {
            if (s_http_news_slots[i].fd == fd) {
                peer_fd = s_http_news_slots[i].peer_fd;
                s_http_news_slots[i].fd = 0;
                s_http_news_slots[i].peer_fd = -1;
                s_http_news_slots[i].responded = 0;
                s_http_news_slots[i].req_len = 0;
                atomic_fetch_sub(&s_http_news_active, 1);
                break;
            }
        }
        pthread_mutex_unlock(&s_http_news_mu);
        if (peer_fd >= 0) {
            if (s_orig_lib_close) s_orig_lib_close(peer_fd);
            else close(peer_fd);
        }
    }
    return s_orig_lib_close ? s_orig_lib_close(fd) : close(fd);
}

/* =========================================================================
 * ARM64 NEON SIMD CPU DXT1 / DXT3 / DXT5 Decoder (_Z9decodeDXTjjjPKhm)
 * Uses vqtbl1q_u8 4-pixel-per-op palette shuffle + zero redundant memset.
 * ========================================================================= */
#if defined(__aarch64__)
typedef struct {
    uint8_t *begin;
    uint8_t *end;
    uint8_t *cap;
} NdkByteVec;

static void *s_orig_decode_dxt = NULL;
static void *(*s_android_op_new)(size_t) = NULL;
static uint8_t s_dxt_row_lut[256][16] __attribute__((aligned(16)));
static _Atomic uint64_t s_dxt_neon_decoded = 0;

static void dxt_neon_init_lut(void) {
    for (uint32_t b = 0; b < 256u; b++) {
        uint8_t p0 = (uint8_t)(((b >> 0) & 3u) * 4u);
        uint8_t p1 = (uint8_t)(((b >> 2) & 3u) * 4u);
        uint8_t p2 = (uint8_t)(((b >> 4) & 3u) * 4u);
        uint8_t p3 = (uint8_t)(((b >> 6) & 3u) * 4u);
        uint8_t *row = s_dxt_row_lut[b];
        row[0]  = p0;     row[1]  = p0 + 1u; row[2]  = p0 + 2u; row[3]  = p0 + 3u;
        row[4]  = p1;     row[5]  = p1 + 1u; row[6]  = p1 + 2u; row[7]  = p1 + 3u;
        row[8]  = p2;     row[9]  = p2 + 1u; row[10] = p2 + 2u; row[11] = p2 + 3u;
        row[12] = p3;     row[13] = p3 + 1u; row[14] = p3 + 2u; row[15] = p3 + 3u;
    }
}

static inline void call_orig_decode_dxt(uint32_t mode, uint32_t width, uint32_t height,
                                        const uint8_t *src, size_t src_bytes, NdkByteVec *out) {
    if (!s_orig_decode_dxt) return;
    register uint32_t r0 __asm__("w0") = mode;
    register uint32_t r1 __asm__("w1") = width;
    register uint32_t r2 __asm__("w2") = height;
    register const uint8_t *r3 __asm__("x3") = src;
    register size_t r4 __asm__("x4") = src_bytes;
    register NdkByteVec *r8 __asm__("x8") = out;
    register void *fn __asm__("x16") = s_orig_decode_dxt;
    __asm__ volatile(
        "blr x16"
        : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3), "+r"(r4), "+r"(r8), "+r"(fn)
        :
        : "x5", "x6", "x7", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x17", "x30",
          "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7",
          "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23",
          "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31",
          "memory", "cc"
    );
}

static inline uint8x16_t dxt_build_color_palette(const uint8_t *colors, uint32_t mode) {
    uint16_t c0 = (uint16_t)colors[0] | ((uint16_t)colors[1] << 8);
    uint16_t c1 = (uint16_t)colors[2] | ((uint16_t)colors[3] << 8);

    uint32_t r0 = (c0 >> 11) & 31u; r0 = (r0 << 3) | (r0 >> 2);
    uint32_t g0 = (c0 >> 5)  & 63u; g0 = (g0 << 2) | (g0 >> 4);
    uint32_t b0 =  c0        & 31u; b0 = (b0 << 3) | (b0 >> 2);

    uint32_t r1 = (c1 >> 11) & 31u; r1 = (r1 << 3) | (r1 >> 2);
    uint32_t g1 = (c1 >> 5)  & 63u; g1 = (g1 << 2) | (g1 >> 4);
    uint32_t b1 =  c1        & 31u; b1 = (b1 << 3) | (b1 >> 2);

    uint8_t alpha_fill = (mode == 1u) ? 255u : 0u;
    uint8_t pal[16] __attribute__((aligned(16)));
    pal[0] = (uint8_t)r0; pal[1] = (uint8_t)g0; pal[2] = (uint8_t)b0; pal[3] = alpha_fill;
    pal[4] = (uint8_t)r1; pal[5] = (uint8_t)g1; pal[6] = (uint8_t)b1; pal[7] = alpha_fill;

    if (mode != 1u || c0 > c1) {
        pal[8]  = (uint8_t)(((2u * r0 + r1) * 21846u) >> 16);
        pal[9]  = (uint8_t)(((2u * g0 + g1) * 21846u) >> 16);
        pal[10] = (uint8_t)(((2u * b0 + b1) * 21846u) >> 16);
        pal[11] = alpha_fill;
        pal[12] = (uint8_t)(((r0 + 2u * r1) * 21846u) >> 16);
        pal[13] = (uint8_t)(((g0 + 2u * g1) * 21846u) >> 16);
        pal[14] = (uint8_t)(((b0 + 2u * b1) * 21846u) >> 16);
        pal[15] = alpha_fill;
    } else {
        pal[8]  = (uint8_t)((r0 + r1) >> 1);
        pal[9]  = (uint8_t)((g0 + g1) >> 1);
        pal[10] = (uint8_t)((b0 + b1) >> 1);
        pal[11] = 255u;
        pal[12] = 0u; pal[13] = 0u; pal[14] = 0u; pal[15] = 0u;
    }
    return vld1q_u8(pal);
}

static inline void dxt1_decode_block_neon(const uint8_t *blk, uint8_t *dst, size_t stride) {
    uint8x16_t pal = dxt_build_color_palette(blk, 1u);
    vst1q_u8(dst,              vqtbl1q_u8(pal, vld1q_u8(s_dxt_row_lut[blk[4]])));
    vst1q_u8(dst + stride,     vqtbl1q_u8(pal, vld1q_u8(s_dxt_row_lut[blk[5]])));
    vst1q_u8(dst + stride * 2, vqtbl1q_u8(pal, vld1q_u8(s_dxt_row_lut[blk[6]])));
    vst1q_u8(dst + stride * 3, vqtbl1q_u8(pal, vld1q_u8(s_dxt_row_lut[blk[7]])));
}

static inline void dxt3_decode_block_neon(const uint8_t *blk, uint8_t *dst, size_t stride) {
    uint8x16_t pal = dxt_build_color_palette(blk + 8, 3u);
    for (uint32_t row = 0; row < 4u; row++) {
        uint8x16_t px = vqtbl1q_u8(pal, vld1q_u8(s_dxt_row_lut[blk[12u + row]]));
        uint8_t ab0 = blk[row * 2u];
        uint8_t ab1 = blk[row * 2u + 1u];
        uint8_t a0 = (uint8_t)((ab0 & 0x0fu) * 17u);
        uint8_t a1 = (uint8_t)((ab0 >> 4)    * 17u);
        uint8_t a2 = (uint8_t)((ab1 & 0x0fu) * 17u);
        uint8_t a3 = (uint8_t)((ab1 >> 4)    * 17u);
        px = vsetq_lane_u8(a0, px, 3);
        px = vsetq_lane_u8(a1, px, 7);
        px = vsetq_lane_u8(a2, px, 11);
        px = vsetq_lane_u8(a3, px, 15);
        vst1q_u8(dst + row * stride, px);
    }
}

static inline void dxt5_decode_block_neon(const uint8_t *blk, uint8_t *dst, size_t stride) {
    uint32_t a0 = blk[0];
    uint32_t a1 = blk[1];
    uint8_t alpha[8];
    alpha[0] = (uint8_t)a0;
    alpha[1] = (uint8_t)a1;
    if (a0 > a1) {
        alpha[2] = (uint8_t)(((6u * a0 + 1u * a1) * 9363u) >> 16);
        alpha[3] = (uint8_t)(((5u * a0 + 2u * a1) * 9363u) >> 16);
        alpha[4] = (uint8_t)(((4u * a0 + 3u * a1) * 9363u) >> 16);
        alpha[5] = (uint8_t)(((3u * a0 + 4u * a1) * 9363u) >> 16);
        alpha[6] = (uint8_t)(((2u * a0 + 5u * a1) * 9363u) >> 16);
        alpha[7] = (uint8_t)(((1u * a0 + 6u * a1) * 9363u) >> 16);
    } else {
        alpha[2] = (uint8_t)(((4u * a0 + 1u * a1) * 13108u) >> 16);
        alpha[3] = (uint8_t)(((3u * a0 + 2u * a1) * 13108u) >> 16);
        alpha[4] = (uint8_t)(((2u * a0 + 3u * a1) * 13108u) >> 16);
        alpha[5] = (uint8_t)(((1u * a0 + 4u * a1) * 13108u) >> 16);
        alpha[6] = 0u;
        alpha[7] = 255u;
    }

    uint64_t abits = 0;
    memcpy(&abits, blk + 2, 6);
    uint8x16_t pal = dxt_build_color_palette(blk + 8, 5u);

    for (uint32_t row = 0; row < 4u; row++) {
        uint8x16_t px = vqtbl1q_u8(pal, vld1q_u8(s_dxt_row_lut[blk[12u + row]]));
        uint32_t rbits = (uint32_t)((abits >> (row * 12u)) & 0xfffu);
        px = vsetq_lane_u8(alpha[rbits & 7u],         px, 3);
        px = vsetq_lane_u8(alpha[(rbits >> 3) & 7u],  px, 7);
        px = vsetq_lane_u8(alpha[(rbits >> 6) & 7u],  px, 11);
        px = vsetq_lane_u8(alpha[(rbits >> 9) & 7u],  px, 15);
        vst1q_u8(dst + row * stride, px);
    }
}

__attribute__((visibility("hidden"), used, noinline))
void nfsu2_decode_dxt_neon_impl(uint32_t mode, uint32_t width, uint32_t height,
                                const uint8_t *src, size_t src_bytes, NdkByteVec *out) {
    uint64_t bw = ((uint64_t)width + 3ULL) >> 2;
    uint64_t bh = ((uint64_t)height + 3ULL) >> 2;
    uint32_t bbytes = (mode == 1u) ? 8u : 16u;
    if ((mode != 1u && mode != 3u && mode != 5u) || !width || !height || !src || !out ||
        !s_android_op_new || bw * bh * (uint64_t)bbytes > src_bytes ||
        (uint64_t)width * (uint64_t)height > 0x1fffffffULL) {
        call_orig_decode_dxt(mode, width, height, src, src_bytes, out);
        return;
    }

    size_t total_bytes = (size_t)width * (size_t)height * 4u;
    uint8_t *dst = (uint8_t *)s_android_op_new(total_bytes);
    out->begin = dst;
    out->end   = dst + total_bytes;
    out->cap   = dst + total_bytes;

    size_t stride = (size_t)width * 4u;
    uint32_t full_bx = width >> 2;
    uint32_t full_by = height >> 2;
    const uint8_t *blk = src;

    if (mode == 1u) {
        for (uint32_t by = 0; by < (uint32_t)bh; by++) {
            uint8_t *row_base = dst + (size_t)(by * 4u) * stride;
            if (by < full_by) {
                for (uint32_t bx = 0; bx < full_bx; bx++, blk += 8) {
                    dxt1_decode_block_neon(blk, row_base + (size_t)bx * 16u, stride);
                }
                if (full_bx < (uint32_t)bw) {
                    uint8_t tmp[64] __attribute__((aligned(16)));
                    dxt1_decode_block_neon(blk, tmp, 16u);
                    blk += 8;
                    size_t copy_bytes = (size_t)(width - full_bx * 4u) * 4u;
                    uint8_t *ed = row_base + (size_t)full_bx * 16u;
                    for (uint32_t py = 0; py < 4u; py++) {
                        memcpy(ed + py * stride, tmp + py * 16u, copy_bytes);
                    }
                }
            } else {
                uint32_t copy_h = height - by * 4u;
                for (uint32_t bx = 0; bx < (uint32_t)bw; bx++, blk += 8) {
                    uint8_t tmp[64] __attribute__((aligned(16)));
                    dxt1_decode_block_neon(blk, tmp, 16u);
                    uint32_t rem_w = width - bx * 4u;
                    size_t copy_bytes = (size_t)(rem_w < 4u ? rem_w : 4u) * 4u;
                    uint8_t *ed = row_base + (size_t)bx * 16u;
                    for (uint32_t py = 0; py < copy_h; py++) {
                        memcpy(ed + py * stride, tmp + py * 16u, copy_bytes);
                    }
                }
            }
        }
    } else if (mode == 3u) {
        for (uint32_t by = 0; by < (uint32_t)bh; by++) {
            uint8_t *row_base = dst + (size_t)(by * 4u) * stride;
            if (by < full_by) {
                for (uint32_t bx = 0; bx < full_bx; bx++, blk += 16) {
                    dxt3_decode_block_neon(blk, row_base + (size_t)bx * 16u, stride);
                }
                if (full_bx < (uint32_t)bw) {
                    uint8_t tmp[64] __attribute__((aligned(16)));
                    dxt3_decode_block_neon(blk, tmp, 16u);
                    blk += 16;
                    size_t copy_bytes = (size_t)(width - full_bx * 4u) * 4u;
                    uint8_t *ed = row_base + (size_t)full_bx * 16u;
                    for (uint32_t py = 0; py < 4u; py++) {
                        memcpy(ed + py * stride, tmp + py * 16u, copy_bytes);
                    }
                }
            } else {
                uint32_t copy_h = height - by * 4u;
                for (uint32_t bx = 0; bx < (uint32_t)bw; bx++, blk += 16) {
                    uint8_t tmp[64] __attribute__((aligned(16)));
                    dxt3_decode_block_neon(blk, tmp, 16u);
                    uint32_t rem_w = width - bx * 4u;
                    size_t copy_bytes = (size_t)(rem_w < 4u ? rem_w : 4u) * 4u;
                    uint8_t *ed = row_base + (size_t)bx * 16u;
                    for (uint32_t py = 0; py < copy_h; py++) {
                        memcpy(ed + py * stride, tmp + py * 16u, copy_bytes);
                    }
                }
            }
        }
    } else {
        for (uint32_t by = 0; by < (uint32_t)bh; by++) {
            uint8_t *row_base = dst + (size_t)(by * 4u) * stride;
            if (by < full_by) {
                for (uint32_t bx = 0; bx < full_bx; bx++, blk += 16) {
                    dxt5_decode_block_neon(blk, row_base + (size_t)bx * 16u, stride);
                }
                if (full_bx < (uint32_t)bw) {
                    uint8_t tmp[64] __attribute__((aligned(16)));
                    dxt5_decode_block_neon(blk, tmp, 16u);
                    blk += 16;
                    size_t copy_bytes = (size_t)(width - full_bx * 4u) * 4u;
                    uint8_t *ed = row_base + (size_t)full_bx * 16u;
                    for (uint32_t py = 0; py < 4u; py++) {
                        memcpy(ed + py * stride, tmp + py * 16u, copy_bytes);
                    }
                }
            } else {
                uint32_t copy_h = height - by * 4u;
                for (uint32_t bx = 0; bx < (uint32_t)bw; bx++, blk += 16) {
                    uint8_t tmp[64] __attribute__((aligned(16)));
                    dxt5_decode_block_neon(blk, tmp, 16u);
                    uint32_t rem_w = width - bx * 4u;
                    size_t copy_bytes = (size_t)(rem_w < 4u ? rem_w : 4u) * 4u;
                    uint8_t *ed = row_base + (size_t)bx * 16u;
                    for (uint32_t py = 0; py < copy_h; py++) {
                        memcpy(ed + py * stride, tmp + py * 16u, copy_bytes);
                    }
                }
            }
        }
    }

    uint64_t cnt = atomic_fetch_add_explicit(&s_dxt_neon_decoded, 1, memory_order_relaxed) + 1u;
    if (cnt == 1u || (cnt % 256u) == 0u) {
        __android_log_print(ANDROID_LOG_INFO, "NFSU2-DXT",
            "ARM64 NEON decoded %llu CPU fallback textures (last: DXT%u %ux%u)",
            (unsigned long long)cnt, mode, width, height);
    }
}

__attribute__((naked))
static void hook_decodeDXT_trampoline(void) {
    __asm__ volatile(
        "mov x5, x8\n"
        "b nfsu2_decode_dxt_neon_impl\n"
    );
}
#endif

static void roam_android_install_hooks(void) {
    if (atomic_load(&g_hooks_installed) || !g_p_recomp_lookup) return;
    pthread_mutex_lock(&s_hooks_mu);
    if (atomic_load(&g_hooks_installed) || !g_p_recomp_lookup) {
        pthread_mutex_unlock(&s_hooks_mu);
        return;
    }

    Dl_info dlinfo;
    if (!dladdr((void *)g_p_recomp_lookup, &dlinfo) || !dlinfo.dli_fbase) {
        __android_log_print(ANDROID_LOG_ERROR, "NFSU2-Hook", "Failed to resolve lib base via dladdr");
        pthread_mutex_unlock(&s_hooks_mu);
        return;
    }

    uintptr_t lib_base = (uintptr_t)dlinfo.dli_fbase;
    s_lib_base = lib_base;
    long page_sz = sysconf(_SC_PAGESIZE);
    if (page_sz <= 0) page_sz = 16384;

    static const uint8_t EXPECTED_4A[16] = {
        0xff, 0xc3, 0x01, 0xd1, 0xfd, 0x7b, 0x01, 0xa9,
        0xfc, 0x6f, 0x02, 0xa9, 0xfa, 0x67, 0x03, 0xa9
    };
    static const uint8_t EXPECTED_5C[16] = {
        0xff, 0x03, 0x02, 0xd1, 0xfd, 0x7b, 0x02, 0xa9,
        0xfc, 0x6f, 0x03, 0xa9, 0xfa, 0x67, 0x04, 0xa9
    };
    static const uint8_t EXPECTED_RADAR[16] = {
        0xfd, 0x7b, 0xba, 0xa9, 0xfc, 0x6f, 0x01, 0xa9,
        0xfa, 0x67, 0x02, 0xa9, 0xf8, 0x5f, 0x03, 0xa9
    };
    static const uint8_t EXPECTED_RECOMP_HOOK[16] = {
        0xff, 0x43, 0x01, 0xd1, 0xe8, 0x0b, 0x00, 0xfd,
        0xfd, 0x7b, 0x02, 0xa9, 0xf6, 0x57, 0x03, 0xa9
    };

    void *target_4a = (void *)(lib_base + 0x1464be0);
    if (memcmp(target_4a, EXPECTED_4A, 16) == 0) {
        s_orig_4a5d90 = arm64_inline_hook(target_4a, (void *)hook_sub_004a5d90);
        __android_log_print(ANDROID_LOG_INFO, "NFSU2-Hook",
                            "Hooked sub_004a5d90 (garage car viewer) at %p (orig: %p)",
                            target_4a, s_orig_4a5d90);
    } else {
        __android_log_print(ANDROID_LOG_WARN, "NFSU2-Hook",
                            "sub_004a5d90 prefix mismatch at %p", target_4a);
    }

    void *target_5c = (void *)(lib_base + 0x2d762b0);
    if (memcmp(target_5c, EXPECTED_5C, 16) == 0) {
        s_orig_5c7ec0 = arm64_inline_hook(target_5c, (void *)hook_sub_005c7ec0);
        __android_log_print(ANDROID_LOG_INFO, "NFSU2-Hook",
                            "Hooked sub_005c7ec0 (camera setup) at %p (orig: %p)",
                            target_5c, s_orig_5c7ec0);
    } else {
        __android_log_print(ANDROID_LOG_WARN, "NFSU2-Hook",
                            "sub_005c7ec0 prefix mismatch at %p", target_5c);
    }

    void *target_radar = (void *)(lib_base + 0x2754a8c);
    if (memcmp(target_radar, EXPECTED_RADAR, 16) == 0) {
        s_orig_5caad0 = arm64_inline_hook(target_radar, (void *)hook_sub_005caad0);
        __android_log_print(ANDROID_LOG_INFO, "NFSU2-Hook",
                            "Hooked sub_005caad0 (RenderRadar) at %p (orig: %p)",
                            target_radar, s_orig_5caad0);
    } else {
        __android_log_print(ANDROID_LOG_WARN, "NFSU2-Hook",
                            "sub_005caad0 prefix mismatch at %p", target_radar);
    }

    void *target_recomp_hook = (void *)(lib_base + 0x004ae2dc);
    if (memcmp(target_recomp_hook, EXPECTED_RECOMP_HOOK, 16) == 0) {
        s_orig_recomp_hook = (recomp_hook_func_t)arm64_inline_hook(target_recomp_hook, (void *)hook_recomp_hook);
        __android_log_print(ANDROID_LOG_INFO, "NFSU2-Hook",
                            "Hooked recomp_hook at %p (orig: %p)",
                            target_recomp_hook, s_orig_recomp_hook);
    } else {
        __android_log_print(ANDROID_LOG_WARN, "NFSU2-Hook",
                            "recomp_hook prefix mismatch at %p", target_recomp_hook);
    }

    // Also update k_functions dispatch table
    uintptr_t k_4a = lib_base + 0x9778160;
    if (*(uint32_t *)k_4a == 0x004a5d90) {
        if (!s_orig_4a5d90) {
            s_orig_4a5d90 = *(void **)(k_4a + 8);
        }
        uintptr_t page = k_4a & ~((uintptr_t)page_sz - 1);
        mprotect((void *)page, page_sz * 2, PROT_READ | PROT_WRITE);
        *(void **)(k_4a + 8) = (void *)hook_sub_004a5d90;
        __android_log_print(ANDROID_LOG_INFO, "NFSU2-Hook", "Updated k_functions[0x004a5d90] (orig: %p)", s_orig_4a5d90);
    }

    uintptr_t k_5c = lib_base + 0x9793cd0;
    if (*(uint32_t *)k_5c == 0x005c7ec0) {
        uintptr_t page = k_5c & ~((uintptr_t)page_sz - 1);
        mprotect((void *)page, page_sz * 2, PROT_READ | PROT_WRITE);
        *(void **)(k_5c + 8) = (void *)hook_sub_005c7ec0;
        __android_log_print(ANDROID_LOG_INFO, "NFSU2-Hook", "Updated k_functions[0x005c7ec0]");
    }

    uintptr_t k_radar = lib_base + 0x9793f10;
    if (*(uint32_t *)k_radar == 0x005caad0) {
        uintptr_t page = k_radar & ~((uintptr_t)page_sz - 1);
        mprotect((void *)page, page_sz * 2, PROT_READ | PROT_WRITE);
        *(void **)(k_radar + 8) = (void *)hook_sub_005caad0;
        __android_log_print(ANDROID_LOG_INFO, "NFSU2-Hook", "Updated k_functions[0x005caad0]");
    }

    // 1. sub_004172d0 (AI rubberbanding catchup normalization)
    void *target_41 = g_p_recomp_lookup ? (void *)g_p_recomp_lookup(0x004172d0u) : NULL;
    if (target_41) {
        s_orig_4172d0 = (recomp_void_func_t)arm64_inline_hook(target_41, (void *)hook_sub_004172d0);
        __android_log_print(ANDROID_LOG_INFO, "NFSU2-Hook", "Hooked sub_004172d0 (AI catchup) at %p (orig: %p)", target_41, s_orig_4172d0);
    }
    uintptr_t k_41 = lib_base + 0x9768b90;
    if (*(uint32_t *)k_41 == 0x004172d0) {
        uintptr_t page = k_41 & ~((uintptr_t)page_sz - 1);
        mprotect((void *)page, page_sz * 2, PROT_READ | PROT_WRITE);
        *(void **)(k_41 + 8) = (void *)hook_sub_004172d0;
        __android_log_print(ANDROID_LOG_INFO, "NFSU2-Hook", "Updated k_functions[0x004172d0]");
    }

    // 2. sub_005ff490 (Online/LAN 30 FPS cap uncap)
    void *target_5f = g_p_recomp_lookup ? (void *)g_p_recomp_lookup(0x005ff490u) : NULL;
    if (target_5f) {
        s_orig_5ff490 = (recomp_void_func_t)arm64_inline_hook(target_5f, (void *)hook_sub_005ff490);
        __android_log_print(ANDROID_LOG_INFO, "NFSU2-Hook", "Hooked sub_005ff490 (online 30fps cap) at %p (orig: %p)", target_5f, s_orig_5ff490);
    }
    uintptr_t k_5f = lib_base + 0x97999b0;
    if (*(uint32_t *)k_5f == 0x005ff490) {
        uintptr_t page = k_5f & ~((uintptr_t)page_sz - 1);
        mprotect((void *)page, page_sz * 2, PROT_READ | PROT_WRITE);
        *(void **)(k_5f + 8) = (void *)hook_sub_005ff490;
        __android_log_print(ANDROID_LOG_INFO, "NFSU2-Hook", "Updated k_functions[0x005ff490]");
    }

    // 3. sub_00492e10 (Acid particle update dt scaling)
    void *target_49 = g_p_recomp_lookup ? (void *)g_p_recomp_lookup(0x00492e10u) : NULL;
    if (target_49) {
        s_orig_492e10 = (recomp_void_func_t)arm64_inline_hook(target_49, (void *)hook_sub_00492e10);
        __android_log_print(ANDROID_LOG_INFO, "NFSU2-Hook", "Hooked sub_00492e10 (particles dt) at %p (orig: %p)", target_49, s_orig_492e10);
    }
    uintptr_t k_49 = lib_base + 0x9775a90;
    if (*(uint32_t *)k_49 == 0x00492e10) {
        uintptr_t page = k_49 & ~((uintptr_t)page_sz - 1);
        mprotect((void *)page, page_sz * 2, PROT_READ | PROT_WRITE);
        *(void **)(k_49 + 8) = (void *)hook_sub_00492e10;
        __android_log_print(ANDROID_LOG_INFO, "NFSU2-Hook", "Updated k_functions[0x00492e10]");
    }

    // 4. sub_0061ad80 (NOS streaking flares trail length)
    void *target_61 = g_p_recomp_lookup ? (void *)g_p_recomp_lookup(0x0061ad80u) : NULL;
    if (target_61) {
        s_orig_61ad80 = (recomp_void_func_t)arm64_inline_hook(target_61, (void *)hook_sub_0061ad80);
        __android_log_print(ANDROID_LOG_INFO, "NFSU2-Hook", "Hooked sub_0061ad80 (NOS trail) at %p (orig: %p)", target_61, s_orig_61ad80);
    }
    uintptr_t k_61 = lib_base + 0x979b8d0;
    if (*(uint32_t *)k_61 == 0x0061ad80) {
        uintptr_t page = k_61 & ~((uintptr_t)page_sz - 1);
        mprotect((void *)page, page_sz * 2, PROT_READ | PROT_WRITE);
        *(void **)(k_61 + 8) = (void *)hook_sub_0061ad80;
        __android_log_print(ANDROID_LOG_INFO, "NFSU2-Hook", "Updated k_functions[0x0061ad80]");
    }

    // 5. sub_00483b40 (EAXSound::Update audio pitch carry)
    void *target_48 = g_p_recomp_lookup ? (void *)g_p_recomp_lookup(0x00483b40u) : NULL;
    if (target_48) {
        s_orig_483b40 = (recomp_void_func_t)arm64_inline_hook(target_48, (void *)hook_sub_00483b40);
        __android_log_print(ANDROID_LOG_INFO, "NFSU2-Hook", "Hooked sub_00483b40 (EAX audio dt) at %p (orig: %p)", target_48, s_orig_483b40);
    }
    uintptr_t k_48 = lib_base + 0x9774540;
    if (*(uint32_t *)k_48 == 0x00483b40) {
        uintptr_t page = k_48 & ~((uintptr_t)page_sz - 1);
        mprotect((void *)page, page_sz * 2, PROT_READ | PROT_WRITE);
        *(void **)(k_48 + 8) = (void *)hook_sub_00483b40;
        __android_log_print(ANDROID_LOG_INFO, "NFSU2-Hook", "Updated k_functions[0x00483b40]");
    }

    // 6. sub_00600590 (Player::Update HUD step -> roam_game_hud player tags)
    void *target_60 = g_p_recomp_lookup ? (void *)g_p_recomp_lookup(0x00600590u) : NULL;
    if (target_60 && !s_orig_600590) {
        s_orig_600590 = (recomp_void_func_t)arm64_inline_hook(target_60, (void *)hook_sub_00600590);
        __android_log_print(ANDROID_LOG_INFO, "NFSU2-Hook", "Hooked sub_00600590 (Player HUD -> roam_game_hud) at %p (orig: %p)", target_60, s_orig_600590);
    }
    uintptr_t k_60 = lib_base + 0x979da90;
    if (*(uint32_t *)k_60 == 0x00600590u) {
        uintptr_t page = k_60 & ~((uintptr_t)page_sz - 1);
        mprotect((void *)page, page_sz * 2, PROT_READ | PROT_WRITE);
        *(void **)(k_60 + 8) = (void *)hook_sub_00600590;
        __android_log_print(ANDROID_LOG_INFO, "NFSU2-Hook", "Updated k_functions[0x00600590]");
    }

    // Patch GOT slot for recomp_hook so PLT jumps directly to our hook
    uintptr_t got_recomp_hook = lib_base + 0x97dd4a8;
    uintptr_t got_page = got_recomp_hook & ~((uintptr_t)page_sz - 1);
    if (mprotect((void *)got_page, page_sz * 2, PROT_READ | PROT_WRITE) == 0) {
        *(void **)got_recomp_hook = (void *)hook_recomp_hook;
        __android_log_print(ANDROID_LOG_INFO, "NFSU2-Hook", "Patched GOT entry for recomp_hook");
    }

    // Hook dispatchGuestD3D9 for redundant D3D9 state deduplication and Present telemetry
    void *h_main = dlopen("libnfsu2_android.so", RTLD_NOLOAD | RTLD_GLOBAL);
    void *target_dispatch = dlsym(h_main ? h_main : RTLD_DEFAULT, "_Z17dispatchGuestD3D9jPKjPj");
    if (target_dispatch && !s_orig_dispatch_d3d9) {
        void **got_dispatch = (void **)(lib_base + 0x97ddc88);
        if (*got_dispatch == target_dispatch) {
            uintptr_t gp_start = (uintptr_t)got_dispatch & ~((uintptr_t)page_sz - 1);
            uintptr_t gp_end = ((uintptr_t)(got_dispatch + 1) + (uintptr_t)page_sz - 1) & ~((uintptr_t)page_sz - 1);
            if (mprotect((void *)gp_start, gp_end - gp_start, PROT_READ | PROT_WRITE) == 0) {
                s_orig_dispatch_d3d9 = (dispatch_d3d9_func_t)target_dispatch;
                *got_dispatch = (void *)hook_dispatchGuestD3D9;
                __android_log_print(ANDROID_LOG_INFO, "NFSU2-Hook",
                    "Hooked dispatchGuestD3D9 via GOT at %p (orig: %p)",
                    (void *)got_dispatch, target_dispatch);
            }
        }
        if (!s_orig_dispatch_d3d9) {
            static const uint8_t EXPECTED_DISPATCH_D3D9[16] = {
                0xff, 0xc3, 0x04, 0xd1, 0xfd, 0x7b, 0x0d, 0xa9,
                0xfc, 0x73, 0x00, 0xf9, 0xfa, 0x67, 0x0f, 0xa9
            };
            if (memcmp(target_dispatch, EXPECTED_DISPATCH_D3D9, 16) == 0) {
                s_orig_dispatch_d3d9 = (dispatch_d3d9_func_t)arm64_inline_hook(
                    target_dispatch, (void *)hook_dispatchGuestD3D9);
                __android_log_print(ANDROID_LOG_INFO, "NFSU2-Hook",
                    "Hooked dispatchGuestD3D9 inline at %p (orig: %p)",
                    target_dispatch, (void *)s_orig_dispatch_d3d9);
            } else {
                __android_log_print(ANDROID_LOG_WARN, "NFSU2-Hook",
                    "dispatchGuestD3D9 prefix mismatch at %p", target_dispatch);
            }
        }
    }

    // Tune checkGuestProgress scheduler slices for smooth city-area streaming without handover thrashing:
    // render slice: 3 ms -> 8 ms (0x007a1200 ns); worker slice: 500 us -> 1.5 ms (0x0016e360 ns).
    // checkGuestProgress only yields when a worker (e.g. L5RA.BUN area streamer) is runnable;
    // giving workers 1.5 ms slices avoids zone-boundary stalls while keeping steady driving handover-free.
    uint32_t *slice_insns = (uint32_t *)(lib_base + 0x477ae0);
    if (slice_insns[0] == 0x5294240au &&
        slice_insns[2] == 0x72a000eau &&
        slice_insns[3] == 0x7100013fu &&
        slice_insns[4] == 0x5298d809u &&
        slice_insns[5] == 0x72a005a9u &&
        slice_insns[6] == 0xcb080268u) {
        uintptr_t sp_start = (uintptr_t)&slice_insns[0] & ~((uintptr_t)page_sz - 1);
        uintptr_t sp_end = ((uintptr_t)&slice_insns[6] + (uintptr_t)page_sz - 1) & ~((uintptr_t)page_sz - 1);
        if (mprotect((void *)sp_start, sp_end - sp_start, PROT_READ | PROT_WRITE | PROT_EXEC) == 0) {
            slice_insns[0] = 0x529c6c0au; /* mov  w10, #0xe360 */
            slice_insns[2] = 0x72a002cau; /* movk w10, #0x16, lsl #16 -> 1,500,000 ns (1.5 ms) worker slice */
            slice_insns[4] = 0x52824009u; /* mov  w9,  #0x1200 */
            slice_insns[5] = 0x72a00f49u; /* movk w9,  #0x7a, lsl #16 -> 8,000,000 ns (8 ms) render slice */
            __builtin___clear_cache((char *)&slice_insns[0], (char *)&slice_insns[6]);
            mprotect((void *)sp_start, sp_end - sp_start, PROT_READ | PROT_EXEC);
            __android_log_print(ANDROID_LOG_INFO, "NFSU2-Hook",
                "Patched checkGuestProgress slices: render 3ms->8ms, worker 500us->1.5ms at %p",
                (void *)&slice_insns[0]);
        }
    }

#if defined(__aarch64__)
    // Hook _Z9decodeDXTjjjPKhm via GOT (0x97ddfe0) with ARM64 NEON SIMD DXT1/DXT3/DXT5 decoder
    void *target_decode_dxt = dlsym(h_main ? h_main : RTLD_DEFAULT, "_Z9decodeDXTjjjPKhm");
    if (target_decode_dxt && !s_orig_decode_dxt) {
        void **got_op_new = (void **)(lib_base + 0x97dd518u);
        s_android_op_new = (void *(*)(size_t))(*got_op_new);
        if (!s_android_op_new) {
            s_android_op_new = (void *(*)(size_t))dlsym(h_main ? h_main : RTLD_DEFAULT, "_Znwm");
        }
        void **got_dxt = (void **)(lib_base + 0x97ddfe0u);
        if (s_android_op_new && *got_dxt == target_decode_dxt) {
            dxt_neon_init_lut();
            uintptr_t gs = (uintptr_t)got_dxt & ~((uintptr_t)page_sz - 1);
            uintptr_t ge = ((uintptr_t)(got_dxt + 1) + (uintptr_t)page_sz - 1) & ~((uintptr_t)page_sz - 1);
            if (mprotect((void *)gs, ge - gs, PROT_READ | PROT_WRITE) == 0) {
                s_orig_decode_dxt = target_decode_dxt;
                *got_dxt = (void *)hook_decodeDXT_trampoline;
                __android_log_print(ANDROID_LOG_INFO, "NFSU2-Hook",
                    "Hooked decodeDXT via GOT at %p with ARM64 NEON SIMD (orig: %p, op_new: %p)",
                    (void *)got_dxt, target_decode_dxt, (void *)s_android_op_new);
            }
        }
    }
#endif

    // Hook libnfsu2_android.so libc socket GOT slots (HTTP News + Virtual Switch LAN UDP)
    {
        struct {
            const char *name;
            uintptr_t got_off;
            void *hook;
            void **orig_out;
        } net_got_hooks[] = {
            { "socket",      0x97ddc00u, (void *)hook_lib_socket,      (void **)&s_orig_lib_socket },
            { "bind",        0x97ddb90u, (void *)hook_lib_bind,        (void **)&s_orig_lib_bind },
            { "connect",     0x97ddba8u, (void *)hook_lib_connect,     (void **)&s_orig_lib_connect },
            { "sendto",      0x97ddbe8u, (void *)hook_lib_sendto,      (void **)&s_orig_lib_sendto },
            { "recvfrom",    0x97ddbc8u, (void *)hook_lib_recvfrom,    (void **)&s_orig_lib_recvfrom },
            { "poll",        0x97ddbd8u, (void *)hook_lib_poll,        (void **)&s_orig_lib_poll },
            { "ioctl",       0x97ddbb8u, (void *)hook_lib_ioctl,       (void **)&s_orig_lib_ioctl },
            { "getsockname", 0x97ddbd0u, (void *)hook_lib_getsockname, (void **)&s_orig_lib_getsockname },
            { "close",       0x97ddb50u, (void *)hook_lib_close,       (void **)&s_orig_lib_close },
        };
        for (size_t i = 0; i < sizeof(net_got_hooks) / sizeof(net_got_hooks[0]); i++) {
            if (*net_got_hooks[i].orig_out) continue;
            void **slot = (void **)(lib_base + net_got_hooks[i].got_off);
            if (*slot && *slot != net_got_hooks[i].hook) {
                uintptr_t gs = (uintptr_t)slot & ~((uintptr_t)page_sz - 1);
                uintptr_t ge = ((uintptr_t)(slot + 1) + (uintptr_t)page_sz - 1) & ~((uintptr_t)page_sz - 1);
                if (mprotect((void *)gs, ge - gs, PROT_READ | PROT_WRITE) == 0) {
                    *net_got_hooks[i].orig_out = *slot;
                    *slot = net_got_hooks[i].hook;
                    __android_log_print(ANDROID_LOG_INFO, "NFSU2-News",
                        "Hooked libc %s via GOT at %p (orig: %p)",
                        net_got_hooks[i].name, (void *)slot, *net_got_hooks[i].orig_out);
                }
            }
        }
    }

    // Reduce checkGuestProgress clock/TLS polling frequency by 4x (64 -> 256 yields per check)
    uint32_t *yield_insns = (uint32_t *)(lib_base + 0x477a98);
    if (yield_insns[0] == 0xb9418d09u &&
        yield_insns[1] == 0x11000529u &&
        yield_insns[2] == 0x7200153fu &&
        yield_insns[3] == 0xb9018d09u) {
        uintptr_t yp_start = (uintptr_t)&yield_insns[2] & ~((uintptr_t)page_sz - 1);
        uintptr_t yp_end = ((uintptr_t)&yield_insns[3] + (uintptr_t)page_sz - 1) & ~((uintptr_t)page_sz - 1);
        if (mprotect((void *)yp_start, yp_end - yp_start, PROT_READ | PROT_WRITE | PROT_EXEC) == 0) {
            yield_insns[2] = 0x72001d3fu; /* tst w9, #0xff (256 yields) */
            __builtin___clear_cache((char *)&yield_insns[2], (char *)&yield_insns[3]);
            mprotect((void *)yp_start, yp_end - yp_start, PROT_READ | PROT_EXEC);
            __android_log_print(ANDROID_LOG_INFO, "NFSU2-Hook",
                "Patched checkGuestProgress yield mask: 64 -> 256 at %p",
                (void *)&yield_insns[2]);
        }
    }

    // Load persisted Advanced Options before first device/frame
    adv_options_load();

    // Verify GuestMemory::accessible zero-syscall fast path
    if (s_fn_guest_accessible && s_pp_guest_memory) {
        __android_log_print(ANDROID_LOG_INFO, "NFSU2-Hook",
            "Resolved GuestMemory::accessible=%p (memory ptr=%p) - zero-syscall mem probe active",
            (void *)s_fn_guest_accessible, (void *)s_pp_guest_memory);
    }

    // Hook resolution mode configuration, D3D9 mode enumeration, aspect-ratio lock, and frame-rate spin-limiter disarm
    s_p_guest_render_modes = (uint32_t *)dlsym(h_main ? h_main : RTLD_DEFAULT, "guestRenderModes");
    s_p_first_game_res = (uint8_t *)dlsym(h_main ? h_main : RTLD_DEFAULT, "firstGameResolution");
    s_fn_set_guest_frame_limit = (set_guest_frame_limit_fn)dlsym(h_main ? h_main : RTLD_DEFAULT, "_Z18setGuestFrameLimitj");

    struct {
        const char *sym;
        uintptr_t got_off;
        void *hook;
        void **orig_out;
    } res_got_hooks[] = {
        { "_Z31configureAndroidResolutionModesv", 0x97ddcf0u,
          (void *)hook_configureAndroidResolutionModes, (void **)&s_orig_configure_res_modes },
        { "nfs_android_resolution", 0x97dd4c0u,
          (void *)hook_nfs_android_resolution, (void **)&s_orig_nfs_android_res },
        { "_ZN4dxvk3wsi14getDisplayModeEPvjPNS0_7WsiModeE", 0x97df030u,
          (void *)hook_wsi_getDisplayMode, (void **)&s_orig_wsi_get_display_mode },
        { "nfs_widescreen_init", 0x97ddd28u,
          (void *)hook_nfs_widescreen_init, (void **)&s_orig_widescreen_init },
        { "nfs_widescreen_set_resolution", 0x97ddd08u,
          (void *)hook_nfs_widescreen_set_resolution, (void **)&s_orig_widescreen_set_res },
        { "nfs_widescreen_apply_frame_rate", 0x97ddc90u,
          (void *)hook_nfs_widescreen_apply_frame_rate, (void **)&s_orig_widescreen_apply_fps },
    };
    for (size_t i = 0; i < sizeof(res_got_hooks) / sizeof(res_got_hooks[0]); i++) {
        void *target = dlsym(h_main ? h_main : RTLD_DEFAULT, res_got_hooks[i].sym);
        if (!target || *res_got_hooks[i].orig_out) continue;
        void **slot = (void **)(lib_base + res_got_hooks[i].got_off);
        if (*slot == target) {
            uintptr_t gs = (uintptr_t)slot & ~((uintptr_t)page_sz - 1);
            uintptr_t ge = ((uintptr_t)(slot + 1) + (uintptr_t)page_sz - 1) & ~((uintptr_t)page_sz - 1);
            if (mprotect((void *)gs, ge - gs, PROT_READ | PROT_WRITE) == 0) {
                *res_got_hooks[i].orig_out = target;
                *slot = res_got_hooks[i].hook;
                __android_log_print(ANDROID_LOG_INFO, "NFSU2-Hook",
                    "Hooked %s via GOT at %p (orig: %p)",
                    res_got_hooks[i].sym, (void *)slot, target);
            }
        }
    }

    // Hook Display Options & Customize Display frontend to inject "Advanced Options" right before "Default Settings"
    struct {
        const char *name;
        uint32_t guest_va;
        uintptr_t k_off;
        void *hook;
        recomp_void_func_t *orig_out;
    } adv_fe_hooks[] = {
        { "AddActionBtn",                 0x0054ee40u, 0x97916d0u, (void *)hook_sub_0054ee40, &s_orig_54ee40 },
        { "PCOCustomizeSettings::Refresh",0x0049b960u, 0x977ee20u, (void *)hook_sub_0049b960, &s_orig_49b960 },
        { "PCOCustomizeSettings::OnInput",0x0049b930u, 0x977ee10u, (void *)hook_sub_0049b930, &s_orig_49b930 },
        { "CustomizeDisplay::Build",      0x004b6510u, 0x9782990u, (void *)hook_sub_004b6510, &s_orig_4b6510 },
        { "PCOVSync::OnInput",            0x0049b8a0u, 0x977edf0u, (void *)hook_sub_0049b8a0, &s_orig_49b8a0 },
        { "PCOVSync::Refresh",            0x0049b8e0u, 0x977ee00u, (void *)hook_sub_0049b8e0, &s_orig_49b8e0 },
    };
    for (size_t i = 0; i < sizeof(adv_fe_hooks) / sizeof(adv_fe_hooks[0]); i++) {
        void *target = g_p_recomp_lookup ? (void *)g_p_recomp_lookup(adv_fe_hooks[i].guest_va) : NULL;
        if (target && !*adv_fe_hooks[i].orig_out) {
            *adv_fe_hooks[i].orig_out = arm64_inline_hook(target, adv_fe_hooks[i].hook);
            __android_log_print(ANDROID_LOG_INFO, "NFSU2-Hook",
                "Hooked %s (0x%08x) at %p (orig: %p)",
                adv_fe_hooks[i].name, adv_fe_hooks[i].guest_va, target, (void *)*adv_fe_hooks[i].orig_out);
        }
        uintptr_t k_entry = lib_base + adv_fe_hooks[i].k_off;
        if (*(uint32_t *)k_entry == adv_fe_hooks[i].guest_va) {
            uintptr_t kp = k_entry & ~((uintptr_t)page_sz - 1);
            if (mprotect((void *)kp, (size_t)page_sz * 2u, PROT_READ | PROT_WRITE) == 0) {
                *(void **)(k_entry + 8u) = adv_fe_hooks[i].hook;
            }
        }
    }

    atomic_store(&g_hooks_installed, 1);
    pthread_mutex_unlock(&s_hooks_mu);
}

void roam_resolution_nav(int dir) {
    /* Disabled: in-game Display Settings resolution slots are managed directly by
     * hook_configureAndroidResolutionModes / hook_nfs_android_resolution without 1280x720.
     * Mutating 0x870d1c on arbitrary menu left/right presses caused unexpected 1280x720 snaps. */
    (void)dir;
}

static void resolution_frame_tick(void) {
    if (!g_p_mem_base || !*g_p_mem_base || !s_custom_modes_ready) return;
    if (!rh_mem_committed(0x86e880u, 24)) return;
    for (uint32_t i = 0; i < 6u; i++) {
        MR32(0x86e880u + i * 4u) = (i < s_custom_mode_count) ? 1u : 0u;
    }
}

static void lobby_frame_tick(void) {
    static int s_lobby_checked = 0;
    static int s_strip_ssl = 0;
    static int s_lobby_patched = 0;
    if (s_lobby_patched || !g_p_mem_base || !*g_p_mem_base) return;
    if (!s_lobby_checked) {
        s_lobby_checked = 1;
        /* Only strip '*' (DirtySock SSL prefix) when using nfsu2-web WSS bridge (LocalOnlineBridge).
         * Classic eahub.eu requires DirtySock SSL and explicitly rejects plain TCP with an SSL bypass error. */
        const char *mode = getenv("NFSU2_ONLINE_MODE");
        s_strip_ssl = (mode && strcmp(mode, "wss") == 0);
        if (!s_strip_ssl) {
            s_lobby_patched = 1;
            __android_log_print(ANDROID_LOG_INFO, "NFSU2",
                "roam: classic online mode active; keeping '*' SSL prefix at 0x007fbdbc for eahub.eu");
            return;
        }
    }
    if (rh_mem_committed(0x007fbdbcu, 16)) {
        uint8_t *p = (uint8_t *)GPTR(0x007fbdbcu);
        if (p && p[0] == '*') {
            memmove(p, p + 1, 15);
            p[15] = '\0';
            s_lobby_patched = 1;
            __android_log_print(ANDROID_LOG_INFO, "NFSU2",
                "roam: patched 0x007fbdbc: removed '*' from lobby host for nfsu2-web WSS plain TCP bridge");
        }
    }
}

// Publish the counters and a bounded memory sample from the guest thread.
static _Atomic uint64_t s_loading_sample = 0;
#include "loading_trace.inc"

static const struct {
    const char *name;
    uint32_t va;
    size_t bytes;
} loading_ranges[] = {
    {"game flow", 0x008654a4u, 16},
    {"car loader", 0x008a3288u, 112},
    {"track streamer phase", 0x0088ec68u, 32},
};
#define LOADING_RANGE_COUNT (sizeof(loading_ranges) / sizeof(loading_ranges[0]))

static pthread_mutex_t s_loading_memory_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct LoadingMemory {
    uintptr_t base;
    uint64_t tick;
    unsigned valid;
    uint32_t words[LOADING_RANGE_COUNT][28];
} s_loading_memory;

static void cache_loading_memory(uint64_t tick) {
    if (pthread_mutex_trylock(&s_loading_memory_mutex) != 0) return;
    s_loading_memory.base = g_p_mem_base ? (uintptr_t)*g_p_mem_base : 0;
    s_loading_memory.tick = tick;
    s_loading_memory.valid = 0;
    for (size_t i = 0; i < LOADING_RANGE_COUNT; ++i) {
        if (rh_mem_committed(loading_ranges[i].va, loading_ranges[i].bytes)) {
            memcpy(s_loading_memory.words[i], GPTR(loading_ranges[i].va), loading_ranges[i].bytes);
            s_loading_memory.valid |= 1u << i;
        }
    }
    pthread_mutex_unlock(&s_loading_memory_mutex);
}

JNIEXPORT jstring JNICALL Java_io_mininxd_nfsu2_net_RoamNativeBridge_nativeLoadingMemory(
        JNIEnv *env, jclass clazz) {
    (void)clazz;
    struct LoadingMemory sample;
    if (pthread_mutex_trylock(&s_loading_memory_mutex) != 0)
        return (*env)->NewStringUTF(env, "Guest memory sample busy\n");
    sample = s_loading_memory;
    pthread_mutex_unlock(&s_loading_memory_mutex);
    if (!sample.base) return (*env)->NewStringUTF(env, "No guest memory sample yet\n");

    char *report = NULL;
    size_t report_size = 0;
    FILE *output = open_memstream(&report, &report_size);
    if (!output) return NULL;
    fprintf(output, "Last render-thread sample at tick %llu\n", (unsigned long long)sample.tick);
    int fd = open("/proc/self/mem", O_RDONLY | O_CLOEXEC);
    if (fd < 0) fprintf(output, "Live self-memory access unavailable (errno %d)\n", errno);
    for (size_t i = 0; i < LOADING_RANGE_COUNT; ++i) {
        fprintf(output, "%s at guest 0x%08x\n", loading_ranges[i].name, loading_ranges[i].va);
        if (!(sample.valid & (1u << i))) {
            fputs("  Region unavailable on last render-thread sample\n", output);
            continue;
        }
        size_t words = loading_ranges[i].bytes / sizeof(uint32_t);
        fputs("  Last frame:", output);
        for (size_t n = 0; n < words; ++n) fprintf(output, " %08x", sample.words[i][n]);
        fputc('\n', output);
        if (fd >= 0) {
            uint32_t live[28];
            ssize_t count = pread(fd, live, loading_ranges[i].bytes,
                                  (off_t)(sample.base + loading_ranges[i].va));
            if (count == (ssize_t)loading_ranges[i].bytes) {
                fputs("  Live:", output);
                for (size_t n = 0; n < words; ++n) fprintf(output, " %08x", live[n]);
                fputc('\n', output);
            } else {
                fprintf(output, "  Live read returned %zd (errno %d)\n", count, count < 0 ? errno : 0);
            }
        }
    }
    if (fd >= 0) close(fd);
    fclose(output);
    jstring result = report ? (*env)->NewStringUTF(env, report) : NULL;
    free(report);
    return result;
}

static void publish_loading_sample(void) {
    const uint32_t flow = rh_mem_committed(0x008654a4u, 4) ? MR32(0x008654a4u) : 0xffu;
    const uint32_t car_busy = rh_mem_committed(0x008a329cu, 4) && MR32(0x008a329cu) != 0;
    const uint32_t stream_phase = rh_mem_committed(0x0088ec68u, 4) ? MR32(0x0088ec68u) : 0xffu;
    const uint64_t tick = (atomic_load_explicit(&s_loading_sample, memory_order_relaxed) >> 32) + 1;
    const uint64_t sample = (tick << 32) | ((stream_phase & 0xffu) << 16)
        | (car_busy << 8) | (flow & 0xffu);
    atomic_store_explicit(&s_loading_sample, sample, memory_order_relaxed);
    trace_loading_state(flow, car_busy, stream_phase);
    if (tick == 1 || (tick & 15u) == 0) cache_loading_memory(tick);
}

JNIEXPORT jlong JNICALL Java_io_mininxd_nfsu2_net_RoamNativeBridge_nativeLoadingSample(
        JNIEnv *env, jclass clazz) {
    (void)env;
    (void)clazz;
    return (jlong)atomic_load_explicit(&s_loading_sample, memory_order_relaxed);
}

static _Atomic int s_tick_in_progress = 0;
__attribute__((visibility("default"))) void nfs_roam_frame_tick(void) {
    if (!roam_android_init_symbols() || !g_p_esp || !*g_p_esp) return;
    roam_android_protect_guest_null_page();
    if (atomic_exchange(&s_tick_in_progress, 1) != 0) return;
    publish_loading_sample();
    pace_frame();
    static int s_perf_bound = 0;
    if (!s_perf_bound || (g_frame_count % 300) == 0) {
        s_perf_bound = 1;
        nfs_bind_to_perf_cores();
    }
    g_frame_count++;
    hiddenraces_frame_tick();
    extraoptions_frame_tick();
    garage_frame_tick();
    feng_ui_expand_tick();
    menu_fixes_tick();
    sndlead_frame_tick();
    whine_frame_tick();
    framerate_tick_base_apply();
    lobby_frame_tick();
    framerate_pacing_fix();
    resolution_frame_tick();
    int replay_active = (g_p_mem_base && *g_p_mem_base &&
                         rh_mem_committed(0x008650d0u, 4) && MR32(0x008650d0u) != 0u);
    if (g_p_mem_base && *g_p_mem_base && rh_mem_committed(0x008650b8u, 4)) {
        static int s_last_replay_active = -1;
        static uint32_t s_last_replay_scr = 0xFFFFFFFFu;
        static uint32_t s_last_replay_bad = 0xFFFFFFFFu;
        uint32_t rec = MR32(0x008650b8u);
        uint32_t scr = rh_mem_committed(0x008363ecu, 4) ? MR32(0x008363ecu) : 0u;
        uint32_t bad = (rec && rh_mem_committed(rec + 0x0cu, 4)) ? MR32(rec + 0x0cu) : 0u;
        if (replay_active != s_last_replay_active || (scr != 0u) != (s_last_replay_scr != 0u) || bad != s_last_replay_bad) {
            uint32_t rec_on = (rec && rh_mem_committed(rec + 0x50ecu, 1)) ? MR8(rec + 0x50ecu) : 0u;
            uint32_t rec_f = (rec && rh_mem_committed(rec + 0xb8u, 4)) ? MR32(rec + 0xb8u) : 0u;
            uint32_t rec_s = (rec && rh_mem_committed(rec + 0xbcu, 4)) ? MR32(rec + 0xbcu) : 0u;
            uint32_t wt = rh_mem_committed(0x0086518cu, 4) ? MR32(0x0086518cu) : 0u;
            uint32_t ticks = rh_mem_committed(0x00865140u, 4) ? MR32(0x00865140u) : 0u;
            float wdt = rh_mem_committed(0x00865154u, 4) ? MRF32(0x00865154u) : 0.0f;
            __android_log_print(ANDROID_LOG_INFO, "NFSU2-Replay",
                "state playback=%d ui=0x%08x rec=0x%08x on=%u frames=%u snaps=%u bad=%u ticks=%u wdt=%.5f wt=%u",
                replay_active, scr, rec, rec_on, rec_f, rec_s, bad, ticks, wdt, wt);
            s_last_replay_active = replay_active;
            s_last_replay_scr = scr;
            s_last_replay_bad = bad;
        }
    }
    if (!replay_active) {
        look_camera_frame_tick();
    }
    fe_spinners_tick();
    static int s_gamepad_hooked_tick = 0;
    if (!s_gamepad_hooked_tick) {
        roam_apply_gamepad_layout(0);
        s_gamepad_hooked_tick = 1;
    }
    int is_gameplay = 0;
    if (g_p_mem_base && *g_p_mem_base && rh_mem_committed(0x008654a4u, 4)) {
        is_gameplay = (MR32(0x008654a4u) == 6u);
    }
    static void(*s_gpu_gov_tick)(int) = NULL;
    static int s_gpu_gov_checked = 0;
    if (!s_gpu_gov_checked) {
        s_gpu_gov_checked = 1;
        s_gpu_gov_tick = (void(*)(int))dlsym(RTLD_DEFAULT, "nfs_gpu_governor_tick");
        if (!s_gpu_gov_tick) {
            void* hp = dlopen("libperf_cores.so", RTLD_NOLOAD);
            if (!hp) hp = dlopen("libperf_cores.so", RTLD_NOW | RTLD_GLOBAL);
            if (hp) s_gpu_gov_tick = (void(*)(int))dlsym(hp, "nfs_gpu_governor_tick");
        }
    }
    if (s_gpu_gov_tick) s_gpu_gov_tick(is_gameplay);
    if (!replay_active) {
        roam_game_frame(NULL);
    }
    atomic_store(&s_tick_in_progress, 0);
}

/* Gamepad Right Stick Quick Chat Input & Camera Look */
void roam_stick_input(float x, float y) {
    roam_store_stick(x, y);
    if (!g_hooks_installed) {
        roam_android_init_symbols();
        roam_android_install_hooks();
    }
    static void (*s_cam_stick)(float, float) = NULL;
    static void (*s_garage_stick)(float, float) = NULL;
    if (!s_cam_stick || !s_garage_stick) {
        void *h = dlopen("libgame_core.so", RTLD_NOLOAD);
        if (!h) h = dlopen("libgame_core.so", RTLD_NOW | RTLD_GLOBAL);
        if (h) {
            if (!s_cam_stick) s_cam_stick = (void (*)(float, float))dlsym(h, "nfs_camera_stick_input");
            if (!s_garage_stick) s_garage_stick = (void (*)(float, float))dlsym(h, "nfs_garage_stick_input");
        }
    }
    if (!s_cam_stick) s_cam_stick = (void (*)(float, float))dlsym(RTLD_DEFAULT, "nfs_camera_stick_input");
    if (!s_garage_stick) s_garage_stick = (void (*)(float, float))dlsym(RTLD_DEFAULT, "nfs_garage_stick_input");
    if (s_cam_stick) s_cam_stick(x, y);
    if (s_garage_stick) s_garage_stick(x, y);

    // Only process quickchat phrase selection if quickchat menu is ALREADY open.
    // Moving the right stick while driving MUST rotate camera, NOT open quick chat!
    if (g_qc_open < 0) return;

    float r = sqrtf(x * x + y * y);
    if (r < 0.60f) return;

    int dir = (fabsf(x) > fabsf(y)) ? (x > 0.f ? 1 : 3) : (y < 0.f ? 0 : 2);
    int phrase = g_qc_open * 4 + dir;
    g_qc_open = -1;
    g_qc_open_until = 0;
    atomic_store(&g_say_pick, phrase);
}

/* JNI Interface */
#ifdef __cplusplus
extern "C" {
#endif

jint JNI_OnLoad(JavaVM *vm, void *reserved) {
    (void)reserved;
    g_jvm = vm;
    JNIEnv *env = NULL;
    if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) == JNI_OK) {
        jclass clz = (*env)->FindClass(env, "io/mininxd/nfsu2/net/RoamNativeBridge");
        if (!clz) {
            (*env)->ExceptionClear(env);
            clz = (*env)->FindClass(env, "io/mininxd/nfsu2/AdhocRoamClient");
        }
        if (clz) {
            g_client_class = (jclass)(*env)->NewGlobalRef(env, clz);
            g_mid_on_said = (*env)->GetStaticMethodID(env, g_client_class, "onQuickChatReceived", "(Ljava/lang/String;)V");
            if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); g_mid_on_said = NULL; }
            g_mid_on_send = (*env)->GetStaticMethodID(env, g_client_class, "onNativeSend", "(II[B)V");
            if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); g_mid_on_send = NULL; }
            g_mid_on_lan_udp_send = (*env)->GetStaticMethodID(env, g_client_class, "onNativeLanUdpSend", "(III[B)V");
            if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); g_mid_on_lan_udp_send = NULL; }
            g_mid_on_lan_udp_bind = (*env)->GetStaticMethodID(env, g_client_class, "onNativeLanUdpBind", "(I)V");
            if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); g_mid_on_lan_udp_bind = NULL; }
            (*env)->DeleteLocalRef(env, clz);
        }
        jclass ga_clz = (*env)->FindClass(env, "io/mininxd/nfsu2/GameActivity");
        if (ga_clz) {
            g_game_activity_class = (jclass)(*env)->NewGlobalRef(env, ga_clz);
            g_mid_fetch_news = (*env)->GetStaticMethodID(env, g_game_activity_class, "fetchNewsContent", "()Ljava/lang/String;");
            (*env)->DeleteLocalRef(env, ga_clz);
            if ((*env)->ExceptionCheck(env)) {
                (*env)->ExceptionClear(env);
                g_mid_fetch_news = NULL;
            }
        } else if ((*env)->ExceptionCheck(env)) {
            (*env)->ExceptionClear(env);
        }
    }
    roam_android_init_symbols();
    roam_android_patch_carpool();
    roam_android_install_hooks();
    return JNI_VERSION_1_6;
}

static void roam_do_configure(JNIEnv *env, jstring jRoom, jstring jName, jstring jPeers, jboolean jGhostMode, jint jHubIp) {
    roam_plat_lock();
    g_ghost_mode = (jGhostMode == JNI_TRUE) ? 1 : 0;
    g_hub_ip = (uint32_t)jHubIp;
    if (env) {
        if (jRoom) {
            const char *r = (*(JNIEnv **)env != NULL) ? (*env)->GetStringUTFChars(env, jRoom, NULL) : NULL;
            if (r) {
                snprintf(g_room_name, sizeof g_room_name, "%s", r);
                (*env)->ReleaseStringUTFChars(env, jRoom, r);
            }
        }
        if (jName) {
            const char *n = (*(JNIEnv **)env != NULL) ? (*env)->GetStringUTFChars(env, jName, NULL) : NULL;
            if (n) {
                snprintf(g_player_name, sizeof g_player_name, "%s", n);
                (*env)->ReleaseStringUTFChars(env, jName, n);
            }
        }
        if (jPeers) {
            const char *p = (*(JNIEnv **)env != NULL) ? (*env)->GetStringUTFChars(env, jPeers, NULL) : NULL;
            if (p) {
                snprintf(g_peers_str, sizeof g_peers_str, "%s", p);
                (*env)->ReleaseStringUTFChars(env, jPeers, p);
            }
        }
    }
    atomic_fetch_add(&g_room_gen, 1u);
    atomic_fetch_add(&g_name_gen, 1u);
    if (g_s) {
        g_s->conf.hub_ip = g_hub_ip;
        g_s->conf.hub_port = g_hub_ip ? 47210 : 0;
        g_s->conf.snap_states = 1;
        rc_name_clean(g_s->conf.name, g_player_name, RC_NAME_MAX + 1);
        rc_set_room(g_s, rc_room_hash(g_room_name));
        g_s->hub_hello_tx = INT64_MIN / 4;
        if (!g_hub_ip && g_peers_str[0]) {
            uint32_t pips[16];
            uint16_t ppts[16];
            int np = roam_plat_parse_peers(g_peers_str, 0, g_s->conf.port ? g_s->conf.port : 47210, pips, ppts, 16);
            int64_t now = roam_plat_now_us();
            for (int i = 0; i < np; i++) {
                rc_add_peer(g_s, pips[i], ppts[i], 1, now);
            }
        }
    }
    roam_plat_unlock();
    __android_log_print(ANDROID_LOG_INFO, "NFSU2-Roam", "Configured Native Roam: Room=%s, Name=%s, Peers=%s, GhostMode=%d, Hub=%08x",
                        g_room_name, g_player_name, g_peers_str, g_ghost_mode, g_hub_ip);
}

static void roam_do_receive(JNIEnv *env, jint srcIp, jint srcPort, jbyteArray jData) {
    if (!g_s || !jData) return;
    jsize len = (*env)->GetArrayLength(env, jData);
    if (len <= 0 || len > 1500) return;

    uint8_t buf[1500];
    (*env)->GetByteArrayRegion(env, jData, 0, len, (jbyte *)buf);

    int64_t now = roam_plat_now_us();
    roam_plat_lock();
    g_st.recv++;
    g_st.recv_bytes += (uint64_t)len;
    rc_receive(g_s, (uint32_t)srcIp, (uint16_t)srcPort, buf, (int)len, now);
    roam_plat_unlock();
}

static void roam_do_tick(void) {
    // Only tick the network protocol state here.
    // Game frame operations (camera, roam_game_frame, hidden races, pacing, guest calls)
    // MUST only run synchronously on the main game/render thread via Present in guest_runtime.cpp.
    // Calling game frame logic from an asynchronous Java worker thread corrupts the guest stack and allocator.
    roam_plat_lock();
    if (g_s) rc_tick(g_s, roam_plat_now_us());
    roam_plat_unlock();
}

static void roam_do_say(jint phrase) {
    if (phrase >= 0 && phrase < 16) {
        atomic_store(&g_say_pick, (int)phrase);
    }
}

static void roam_do_stick(jfloat x, jfloat y) {
    roam_stick_input(x, y);
}

static void roam_do_horn(jboolean held) {
    atomic_store(&g_horn_held, (held == JNI_TRUE) ? 1 : 0);
}

/* JNI Bindings for io.mininxd.nfsu2.AdhocRoamClient */
JNIEXPORT void JNICALL Java_io_mininxd_nfsu2_AdhocRoamClient_nativeRoamConfigure(
        JNIEnv *env, jclass clazz, jstring jRoom, jstring jName, jstring jPeers, jboolean jGhostMode, jint jHubIp) {
    (void)clazz;
    roam_do_configure(env, jRoom, jName, jPeers, jGhostMode, jHubIp);
}

JNIEXPORT void JNICALL Java_io_mininxd_nfsu2_AdhocRoamClient_nativeRoamReceive(
        JNIEnv *env, jclass clazz, jint srcIp, jint srcPort, jbyteArray jData) {
    (void)clazz;
    roam_do_receive(env, srcIp, srcPort, jData);
}

JNIEXPORT void JNICALL Java_io_mininxd_nfsu2_AdhocRoamClient_nativeRoamTick(
        JNIEnv *env, jclass clazz) {
    (void)env; (void)clazz;
    roam_do_tick();
}

JNIEXPORT void JNICALL Java_io_mininxd_nfsu2_AdhocRoamClient_nativeRoamSay(
        JNIEnv *env, jclass clazz, jint phrase) {
    (void)env; (void)clazz;
    roam_do_say(phrase);
}

JNIEXPORT void JNICALL Java_io_mininxd_nfsu2_AdhocRoamClient_nativeRoamStick(
        JNIEnv *env, jclass clazz, jfloat x, jfloat y) {
    (void)env; (void)clazz;
    roam_do_stick(x, y);
}

JNIEXPORT void JNICALL Java_io_mininxd_nfsu2_AdhocRoamClient_nativeRoamHorn(
        JNIEnv *env, jclass clazz, jboolean held) {
    (void)env; (void)clazz;
    roam_do_horn(held);
}

/* JNI Bindings for io.mininxd.nfsu2.net.RoamNativeBridge */
JNIEXPORT void JNICALL Java_io_mininxd_nfsu2_net_RoamNativeBridge_nativeRoamConfigure(
        JNIEnv *env, jclass clazz, jstring jRoom, jstring jName, jstring jPeers, jboolean jGhostMode, jint jHubIp) {
    (void)clazz;
    roam_do_configure(env, jRoom, jName, jPeers, jGhostMode, jHubIp);
}

JNIEXPORT void JNICALL Java_io_mininxd_nfsu2_net_RoamNativeBridge_nativeRoamReceive(
        JNIEnv *env, jclass clazz, jint srcIp, jint srcPort, jbyteArray jData) {
    (void)clazz;
    roam_do_receive(env, srcIp, srcPort, jData);
}

JNIEXPORT void JNICALL Java_io_mininxd_nfsu2_net_RoamNativeBridge_nativeLanUdpReceive(
        JNIEnv *env, jclass clazz, jint srcVip, jint dstVip, jint sport, jint dport, jbyteArray jData) {
    (void)clazz;
    (void)dstVip;
    if (!env || !jData) return;
    jsize len = (*env)->GetArrayLength(env, jData);
    if (len <= 0 || len > LAN_UDP_PKT_MAX) return;
    uint8_t buf[LAN_UDP_PKT_MAX];
    (*env)->GetByteArrayRegion(env, jData, 0, len, (jbyte *)buf);
    lan_enqueue_rx((uint32_t)srcVip, (uint16_t)sport, (uint16_t)dport, buf, (size_t)len);
}

JNIEXPORT void JNICALL Java_io_mininxd_nfsu2_net_RoamNativeBridge_nativeSetSwitchStatus(
        JNIEnv *env, jclass clazz, jboolean connected, jint myVip) {
    (void)env;
    (void)clazz;
    atomic_store_explicit(&g_switch_connected, (connected == JNI_TRUE) ? 1 : 0, memory_order_release);
    atomic_store_explicit(&g_switch_vip, (uint32_t)myVip, memory_order_release);
}

JNIEXPORT void JNICALL Java_io_mininxd_nfsu2_net_RoamNativeBridge_nativeRoamTick(
        JNIEnv *env, jclass clazz) {
    (void)env; (void)clazz;
    roam_do_tick();
}

JNIEXPORT void JNICALL Java_io_mininxd_nfsu2_net_RoamNativeBridge_nativeRoamSay(
        JNIEnv *env, jclass clazz, jint phrase) {
    (void)env; (void)clazz;
    roam_do_say(phrase);
}

static void roam_install_gamepad_hooks(uintptr_t base);
static uintptr_t roam_find_nfsu2_base(void *h);

JNIEXPORT void JNICALL Java_io_mininxd_nfsu2_net_RoamNativeBridge_nativeRoamStick(
        JNIEnv *env, jclass clazz, jfloat x, jfloat y) {
    (void)env; (void)clazz;
    roam_do_stick(x, y);
}

#define ROAM_AXIS_Z         0x0b
#define ROAM_AXIS_RX        0x0c
#define ROAM_AXIS_RY        0x0d
#define ROAM_AXIS_RZ        0x0e
#define ROAM_PAD_CAM_DZ     0.12f

enum {
    ROAM_PAD_MODE_AUTO         = 0,
    ROAM_PAD_MODE_Z_RZ         = 1,
    ROAM_PAD_MODE_RX_RY        = 2,
    ROAM_PAD_MODE_DUAL_BIPOLAR = 3
};

typedef struct {
    int32_t device_id;
    int     java_mode;
    int     locked_mode;
} RoamPadDevState;

#define ROAM_MAX_PAD_DEVS 16
static pthread_mutex_t s_pad_cam_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t s_gamepad_hook_mu = PTHREAD_MUTEX_INITIALIZER;
static RoamPadDevState s_pad_devs[ROAM_MAX_PAD_DEVS];
static int             s_pad_dev_count = 0;
static int             s_pad_cam_active = 0;
static int32_t         s_pad_cam_dev = -1;
static uintptr_t       s_nfsu2_base = 0;

typedef bool    (*roam_gamepad_motion_fn)(void *self, const void *event, bool driving, void *set_key);
typedef void    (*roam_set_guest_pad_connected_fn)(bool connected);
typedef float   (*roam_get_axis_fn)(const void *event, int32_t axis, size_t pointer_index);
typedef int32_t (*roam_get_devid_fn)(const void *event);

static roam_gamepad_motion_fn         s_orig_gamepad_motion = NULL;
static roam_set_guest_pad_connected_fn s_orig_set_guest_pad_connected = NULL;
static roam_get_axis_fn               s_p_get_axis = NULL;
static roam_get_devid_fn              s_p_get_devid = NULL;
static int                            s_input_apis_checked = 0;

static void resolve_android_input_apis(void) {
    if (s_input_apis_checked) return;
    s_input_apis_checked = 1;
    s_p_get_axis = (roam_get_axis_fn)dlsym(RTLD_DEFAULT, "AMotionEvent_getAxisValue");
    s_p_get_devid = (roam_get_devid_fn)dlsym(RTLD_DEFAULT, "AInputEvent_getDeviceId");
    if (!s_p_get_axis || !s_p_get_devid) {
        void *la = dlopen("libandroid.so", RTLD_NOLOAD | RTLD_LAZY);
        if (!la) la = dlopen("libandroid.so", RTLD_LAZY);
        if (la) {
            if (!s_p_get_axis) s_p_get_axis = (roam_get_axis_fn)dlsym(la, "AMotionEvent_getAxisValue");
            if (!s_p_get_devid) s_p_get_devid = (roam_get_devid_fn)dlsym(la, "AInputEvent_getDeviceId");
        }
    }
}

static inline float roam_clamp_stick(float v) {
    if (!isfinite(v)) return 0.f;
    if (v < -1.f) return -1.f;
    if (v > 1.f) return 1.f;
    return v;
}

static RoamPadDevState *find_or_add_pad_dev_locked(int32_t dev_id) {
    for (int i = 0; i < s_pad_dev_count; i++) {
        if (s_pad_devs[i].device_id == dev_id) return &s_pad_devs[i];
    }
    int idx = (s_pad_dev_count < ROAM_MAX_PAD_DEVS) ? s_pad_dev_count++ : (ROAM_MAX_PAD_DEVS - 1);
    s_pad_devs[idx].device_id = dev_id;
    s_pad_devs[idx].java_mode = ROAM_PAD_MODE_AUTO;
    s_pad_devs[idx].locked_mode = 0;
    return &s_pad_devs[idx];
}

static void resolve_pad_right_stick_locked(int32_t dev_id, float z, float rz, float rx, float ry, float *out_x, float *out_y) {
    RoamPadDevState *d = find_or_add_pad_dev_locked(dev_id);
    int mode = 0;
    if (d->java_mode == ROAM_PAD_MODE_Z_RZ) {
        mode = 1;
    } else if (d->java_mode == ROAM_PAD_MODE_RX_RY) {
        mode = 2;
    } else if (d->locked_mode != 0) {
        mode = d->locked_mode;
    } else {
        int z_idle_neg = (z < -0.85f && rz < -0.85f) && (fabsf(rx) < 0.25f && fabsf(ry) < 0.25f);
        int rx_idle_neg = (rx < -0.85f && ry < -0.85f) && (fabsf(z) < 0.25f && fabsf(rz) < 0.25f);
        if (z_idle_neg) {
            d->locked_mode = 2;
            mode = 2;
        } else if (rx_idle_neg) {
            d->locked_mode = 1;
            mode = 1;
        } else {
            mode = (hypotf(rx, ry) > hypotf(z, rz) + 0.05f) ? 2 : 1;
        }
    }
    if (mode == 2) {
        *out_x = roam_clamp_stick(rx);
        *out_y = roam_clamp_stick(ry);
    } else {
        *out_x = roam_clamp_stick(z);
        *out_y = roam_clamp_stick(rz);
    }
}

static bool hook_gamepad_motion(void *self, const void *event, bool driving, void *set_key) {
    bool handled = s_orig_gamepad_motion ? s_orig_gamepad_motion(self, event, driving, set_key) : false;
    if (!handled || !self || !event) return handled;

    resolve_android_input_apis();
    float cam_x = 0.f, cam_y = 0.f;
    int32_t dev_id = -1;
    int have_axes = 0;
    if (s_p_get_axis && s_p_get_devid) {
        dev_id = s_p_get_devid(event);
        float z  = s_p_get_axis(event, ROAM_AXIS_Z, 0);
        float rz = s_p_get_axis(event, ROAM_AXIS_RZ, 0);
        float rx = s_p_get_axis(event, ROAM_AXIS_RX, 0);
        float ry = s_p_get_axis(event, ROAM_AXIS_RY, 0);
        pthread_mutex_lock(&s_pad_cam_mu);
        resolve_pad_right_stick_locked(dev_id, z, rz, rx, ry, &cam_x, &cam_y);
        pthread_mutex_unlock(&s_pad_cam_mu);
        *(float *)((uint8_t *)self + 24) = cam_x;
        *(float *)((uint8_t *)self + 28) = cam_y;
        have_axes = 1;
    }
    if (!have_axes) {
        cam_x = roam_clamp_stick(*(const float *)((const uint8_t *)self + 24));
        cam_y = roam_clamp_stick(*(const float *)((const uint8_t *)self + 28));
    }

    float mag = hypotf(cam_x, cam_y);
    int notify_stick = 0;
    float out_x = 0.f, out_y = 0.f;
    uintptr_t nfsu2_base = 0;
    pthread_mutex_lock(&s_pad_cam_mu);
    nfsu2_base = s_nfsu2_base;
    if (mag > ROAM_PAD_CAM_DZ) {
        s_pad_cam_active = 1;
        s_pad_cam_dev = dev_id;
        out_x = cam_x;
        out_y = cam_y;
        notify_stick = 1;
    } else if (s_pad_cam_active && (s_pad_cam_dev < 0 || dev_id < 0 || s_pad_cam_dev == dev_id)) {
        s_pad_cam_active = 0;
        s_pad_cam_dev = -1;
        out_x = 0.f;
        out_y = 0.f;
        notify_stick = 1;
    }
    pthread_mutex_unlock(&s_pad_cam_mu);

    if (mag > 0.5f && nfsu2_base) {
        __atomic_store_n((uint8_t *)(nfsu2_base + 0x97e67d4u), (uint8_t)1, __ATOMIC_RELEASE);
    }
    if (notify_stick) {
        roam_stick_input(out_x, out_y);
    }
    return handled;
}

static void hook_set_guest_pad_connected(bool connected) {
    if (s_orig_set_guest_pad_connected) {
        s_orig_set_guest_pad_connected(connected);
    }
    if (!connected) {
        pthread_mutex_lock(&s_pad_cam_mu);
        int was_active = s_pad_cam_active;
        s_pad_cam_active = 0;
        s_pad_cam_dev = -1;
        s_pad_dev_count = 0;
        pthread_mutex_unlock(&s_pad_cam_mu);
        if (was_active) {
            roam_stick_input(0.f, 0.f);
        }
    }
}

JNIEXPORT void JNICALL Java_io_mininxd_nfsu2_net_RoamNativeBridge_nativeGamepadAxes(
        JNIEnv *env, jclass clazz, jintArray jDeviceIds, jintArray jAxisModes) {
    (void)clazz;
    if (!jDeviceIds || !jAxisModes) {
        pthread_mutex_lock(&s_pad_cam_mu);
        int was_active = s_pad_cam_active;
        s_pad_cam_active = 0;
        s_pad_cam_dev = -1;
        pthread_mutex_unlock(&s_pad_cam_mu);
        if (was_active) {
            roam_stick_input(0.f, 0.f);
        }
        return;
    }

    jsize n = (*env)->GetArrayLength(env, jDeviceIds);
    jsize m = (*env)->GetArrayLength(env, jAxisModes);
    if (n > m) n = m;
    if (n > ROAM_MAX_PAD_DEVS) n = ROAM_MAX_PAD_DEVS;

    jint ids[ROAM_MAX_PAD_DEVS];
    jint modes[ROAM_MAX_PAD_DEVS];
    if (n > 0) {
        (*env)->GetIntArrayRegion(env, jDeviceIds, 0, n, ids);
        (*env)->GetIntArrayRegion(env, jAxisModes, 0, n, modes);
    }

    int reset_stick = 0;
    pthread_mutex_lock(&s_pad_cam_mu);
    int new_count = 0;
    RoamPadDevState updated[ROAM_MAX_PAD_DEVS];
    int active_still_present = 0;
    for (jsize i = 0; i < n; i++) {
        int32_t id = (int32_t)ids[i];
        int locked = 0;
        for (int j = 0; j < s_pad_dev_count; j++) {
            if (s_pad_devs[j].device_id == id && s_pad_devs[j].java_mode == (int)modes[i]) {
                locked = s_pad_devs[j].locked_mode;
                break;
            }
        }
        updated[new_count].device_id = id;
        updated[new_count].java_mode = (int)modes[i];
        updated[new_count].locked_mode = locked;
        if (s_pad_cam_active && s_pad_cam_dev == id) active_still_present = 1;
        new_count++;
    }
    s_pad_dev_count = new_count;
    if (new_count > 0) memcpy(s_pad_devs, updated, (size_t)new_count * sizeof(RoamPadDevState));
    if (s_pad_cam_active && !active_still_present) {
        s_pad_cam_active = 0;
        s_pad_cam_dev = -1;
        reset_stick = 1;
    }
    pthread_mutex_unlock(&s_pad_cam_mu);

    if (reset_stick) {
        roam_stick_input(0.f, 0.f);
    }

    void *h = dlopen("libnfsu2_android.so", RTLD_NOLOAD | RTLD_GLOBAL);
    if (h) {
        roam_install_gamepad_hooks(roam_find_nfsu2_base(h));
    }
}

JNIEXPORT void JNICALL Java_io_mininxd_nfsu2_net_RoamNativeBridge_nativeRoamHorn(
        JNIEnv *env, jclass clazz, jboolean held) {
    (void)env; (void)clazz;
    roam_do_horn(held);
}

JNIEXPORT void JNICALL Java_io_mininxd_nfsu2_net_RoamNativeBridge_nativeSetFrameLimit(
        JNIEnv *env, jclass clazz, jint fps) {
    (void)env; (void)clazz;
    nfs_roam_set_frame_limit((uint32_t)fps);
}

JNIEXPORT void JNICALL Java_io_mininxd_nfsu2_AdhocRoamClient_nativeSetFrameLimit(
        JNIEnv *env, jclass clazz, jint fps) {
    (void)env; (void)clazz;
    nfs_roam_set_frame_limit((uint32_t)fps);
}

JNIEXPORT jlong JNICALL Java_io_mininxd_nfsu2_net_RoamNativeBridge_nativeGetFrameCount(
        JNIEnv *env, jclass clazz) {
    (void)env; (void)clazz;
    return (jlong)g_frame_count;
}

/* JNI Bindings for io.mininxd.nfsu2.net.RoamNativeBridge / GameActivity key mapping query */
static const jint DEFAULT_ACTION_KEYS[11] = {
    0xc8, /* 0: Gas (Action 1) */
    0xd0, /* 1: Brake (Action 2) */
    0xcb, /* 2: Steer Left (Action 3) */
    0xcd, /* 3: Steer Right (Action 4) */
    0x39, /* 4: Handbrake (Action 5) */
    0x38, /* 5: Nitro (Action 6) */
    0x2a, /* 6: Shift Up (Action 7) */
    0x1d, /* 7: Shift Down (Action 8) */
    0x30, /* 8: Look Back (Action 9) */
    0x2e, /* 9: Camera (Action 10) */
    0x13  /* 10: Reset Car (Action 14) */
};

static jintArray get_action_keys_array(JNIEnv *env) {
    jint keys[11];
    memcpy(keys, DEFAULT_ACTION_KEYS, sizeof(keys));

    if (roam_android_init_symbols() && g_p_mem_base && *g_p_mem_base && g_p_esp && *g_p_esp) {
        if (rh_mem_committed(0x86e89cu, 4) && rh_mem_committed(0x86f354u, 4)) {
            uint32_t table_va = MR32(0x86e89cu);
            uint32_t count = MR32(0x86f354u);
            if (table_va != 0 && count > 0 && count < 256 && rh_mem_committed(table_va, count * 40u)) {
                uint8_t filled[11] = {0};
                for (uint32_t i = 0; i < count; i++) {
                    uint32_t entry_va = table_va + i * 40u;
                    uint32_t action = MR32(entry_va);
                    uint32_t raw_key = MR32(entry_va + 0x20u);
                    uint32_t scancode = ((raw_key >> 8) & 0xffu) ? ((raw_key >> 8) & 0xffu) : (raw_key & 0xffu);
                    if (scancode == 0) continue;

                    int idx = -1;
                    switch (action) {
                        case 1:  idx = 0; break; /* Gas */
                        case 2:  idx = 1; break; /* Brake */
                        case 3:  idx = 2; break; /* Steer Left */
                        case 4:  idx = 3; break; /* Steer Right */
                        case 5:  idx = 4; break; /* Handbrake */
                        case 6:  idx = 5; break; /* Nitro */
                        case 7:  idx = 6; break; /* Shift Up */
                        case 8:  idx = 7; break; /* Shift Down */
                        case 9:  idx = 8; break; /* Look Back */
                        case 10: idx = 9; break; /* Camera */
                        case 14: idx = 10; break; /* Reset Car */
                        default: break;
                    }

                    if (idx >= 0 && !filled[idx]) {
                        keys[idx] = (jint)scancode;
                        filled[idx] = 1;
                    }
                }
            }
        }
    }

    jintArray result = (*env)->NewIntArray(env, 11);
    if (result) {
        (*env)->SetIntArrayRegion(env, result, 0, 11, keys);
    }
    return result;
}

JNIEXPORT jintArray JNICALL Java_io_mininxd_nfsu2_net_RoamNativeBridge_nativeGetActionKeys(
        JNIEnv *env, jclass clazz) {
    (void)clazz;
    return get_action_keys_array(env);
}

JNIEXPORT jintArray JNICALL Java_io_mininxd_nfsu2_GameActivity_nativeGetActionKeys(
        JNIEnv *env, jclass clazz) {
    (void)clazz;
    return get_action_keys_array(env);
}

/* JNI Bindings for io.mininxd.nfsu2.PerformanceCores */
JNIEXPORT jint JNICALL Java_io_mininxd_nfsu2_PerformanceCores_nativeBindToPerformanceCores(
        JNIEnv *env, jclass clazz) {
    (void)env; (void)clazz;
    return nfs_bind_to_perf_cores();
}

JNIEXPORT jlong JNICALL Java_io_mininxd_nfsu2_PerformanceCores_nativeGetPerformanceCoresMask(
        JNIEnv *env, jclass clazz) {
    (void)env; (void)clazz;
    long highest_freq = 0;
    long freqs[64] = {0};
    int total_cpus = sysconf(_SC_NPROCESSORS_CONF);
    if (total_cpus <= 0 || total_cpus > 64) total_cpus = 8;
    for (int i = 0; i < total_cpus; i++) {
        char path[128];
        snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", i);
        FILE *f = fopen(path, "r");
        if (f) {
            long freq = 0;
            if (fscanf(f, "%ld", &freq) == 1 && freq > 0) {
                freqs[i] = freq;
                if (freq > highest_freq) highest_freq = freq;
            }
            fclose(f);
        }
    }
    jlong mask = 0;
    long threshold = (long)(highest_freq * 0.80);
    if (highest_freq > 0) {
        for (int i = 0; i < total_cpus; i++) {
            if (freqs[i] >= threshold) mask |= (1ULL << i);
        }
    }
    if (mask == 0) {
        int start = total_cpus > 1 ? total_cpus / 2 : 0;
        for (int i = start; i < total_cpus; i++) mask |= (1ULL << i);
    }
    return mask;
}

JNIEXPORT jint JNICALL Java_io_mininxd_nfsu2_PerformanceCores_nativeGetCoreCount(
        JNIEnv *env, jclass clazz) {
    (void)env; (void)clazz;
    int c = sysconf(_SC_NPROCESSORS_CONF);
    return c > 0 ? c : 8;
}

JNIEXPORT jstring JNICALL Java_io_mininxd_nfsu2_PerformanceCores_nativeGetSummary(
        JNIEnv *env, jclass clazz) {
    (void)clazz;
    char buf[128];
    snprintf(buf, sizeof(buf), "Cores: %ld", sysconf(_SC_NPROCESSORS_CONF));
    return (*env)->NewStringUTF(env, buf);
}



/* ========================================================================= */
/* Gamepad Layout & LS/RS Controller Input Fix                               */
/* ========================================================================= */
struct RoamPadObject {
    uint32_t guidData1;
    uint32_t offset;
    uint32_t type;
    uint32_t flags;
    const char *name;
};

static const char *s_ps2_pad_names[] = {
    "Left Stick X", "Left Stick Y", "Trigger/Gas",
    "Right Stick X", "Right Stick Y", "Right Stick Z",
    "D-Pad",
    "Cross", "Circle", "Square", "Triangle",
    "L1", "R1",
    "Select", "Start",
    "L3", "R3"
};

static const char *s_xbox_pad_names[] = {
    "X Axis", "Y Axis", "Z-Axis",
    "X Rotation", "Y Rotation", "Z Rotation",
    "D-pad",
    "A", "B", "X", "Y",
    "LB", "RB",
    "Back", "Start",
    "LS", "RS"
};

__attribute__((visibility("default")))
int _ZN12GamepadInput9buttonForEi(int code) {
    switch (code) {
        case 96: case 188: case 23: return 0;   /* A, Button 1, Dpad Center -> A */
        case 97: case 189: return 1;           /* B, Button 2 -> B */
        case 99: case 190: return 2;           /* X, Button 3 -> X */
        case 100: case 191: return 3;          /* Y, Button 4 -> Y */
        case 102: case 192: return 4;          /* L1, Button 5 -> L1 */
        case 103: case 193: return 5;          /* R1, Button 6 -> R1 */
        case 104: case 194: return 6;          /* L2, Button 7 -> L2 */
        case 105: case 195: return 7;          /* R2, Button 8 -> R2 */
        case 108: case 197: case 82: return 8; /* Start, Button 10, Menu -> Start */
        case 109: case 196: case 4: return 9;  /* Select, Button 9, Back -> Select */
        case 106: case 198: case 200: case 202: return 10; /* ThumbL (106), Button 11 (198), Button 13 (200), Button 15 (202) -> ThumbL (LS / L3) */
        case 107: case 199: case 201: case 203: return 11; /* ThumbR (107), Button 12 (199), Button 14 (201), Button 16 (203) -> ThumbR (RS / R3) */
        case 19: return 12;                    /* Dpad Up */
        case 20: return 13;                    /* Dpad Down */
        case 21: return 14;                    /* Dpad Left */
        case 22: return 15;                    /* Dpad Right */
        default: return -1;
    }
}

static void roam_patch_got_slot(uintptr_t slot_addr, void *replacement, void **out_orig) {
    if (!slot_addr || !replacement) return;
    void **slot = (void **)slot_addr;
    void *cur = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (cur == replacement) return;
    long ps = sysconf(_SC_PAGESIZE);
    uintptr_t page_size = (ps > 0) ? (uintptr_t)ps : 4096u;
    uintptr_t start = slot_addr & ~(page_size - 1u);
    uintptr_t end = (slot_addr + sizeof(void *) + page_size - 1u) & ~(page_size - 1u);
    if (mprotect((void *)start, end - start, PROT_READ | PROT_WRITE) != 0) return;
    if (out_orig && !*out_orig) *out_orig = cur;
    __atomic_store_n(slot, replacement, __ATOMIC_RELEASE);
}

static void roam_install_gamepad_hooks(uintptr_t base) {
    if (!base) return;
    pthread_mutex_lock(&s_gamepad_hook_mu);
    pthread_mutex_lock(&s_pad_cam_mu);
    if (!s_nfsu2_base) s_nfsu2_base = base;
    pthread_mutex_unlock(&s_pad_cam_mu);
    roam_patch_got_slot(base + 0x97dd700u, (void *)hook_gamepad_motion, (void **)&s_orig_gamepad_motion);
    roam_patch_got_slot(base + 0x97dd550u, (void *)hook_set_guest_pad_connected, (void **)&s_orig_set_guest_pad_connected);
    pthread_mutex_unlock(&s_gamepad_hook_mu);
}

static uintptr_t roam_find_nfsu2_base(void *h) {
    void *sym = dlsym(h ? h : RTLD_DEFAULT, "recomp_lookup");
    if (!sym) sym = dlsym(h ? h : RTLD_DEFAULT, "g_mem_base");
    if (!sym) sym = dlsym(RTLD_DEFAULT, "_ZN12GamepadInput9buttonForEi");
    Dl_info dlinfo;
    if (sym && dladdr(sym, &dlinfo) && dlinfo.dli_fbase) {
        return (uintptr_t)dlinfo.dli_fbase;
    }
    return 0;
}

static void roam_apply_gamepad_layout(int is_ps2) {
    void *h = dlopen("libnfsu2_android.so", RTLD_NOLOAD | RTLD_GLOBAL);
    if (!h) h = dlopen("libnfsu2_android.so", RTLD_LAZY | RTLD_GLOBAL);
    uintptr_t base = roam_find_nfsu2_base(h);
    if (base) {
        uintptr_t page_size = sysconf(_SC_PAGESIZE);
        if (page_size == 0) page_size = 4096;

        /* 1. Hook GOT entries for _ZN12GamepadInput9buttonForEi, motion, and pad disconnect */
        roam_install_gamepad_hooks(base);
        void **got_entry = (void**)(base + 0x97dd968);
        uintptr_t got_page = ((uintptr_t)got_entry) & ~(page_size - 1);
        mprotect((void*)got_page, page_size, PROT_READ | PROT_WRITE);
        *got_entry = (void*)_ZN12GamepadInput9buttonForEi;

        /* 2. Patch padObjects DirectInput names table (Xbox vs PS2 names) */
        uint32_t *p = (uint32_t*)(base + 0x975d880);
        if (p[0] == 0xa36d02e0 && p[1] == 0 && p[2] == 0x2) {
            uintptr_t pad_page = (base + 0x975d880) & ~(page_size - 1);
            mprotect((void*)pad_page, page_size, PROT_READ | PROT_WRITE);
            struct RoamPadObject *objs = (struct RoamPadObject*)(base + 0x975d880);
            const char **names = is_ps2 ? s_ps2_pad_names : s_xbox_pad_names;
            for (int i = 0; i < 17; i++) {
                objs[i].name = names[i];
            }
        }

        /* 3. Patch device name ("PlayStation 2" vs "Xbox Controller") */
        char *dev_name = (char*)(base + 0x18511e);
        uintptr_t dev_name_page = ((uintptr_t)dev_name) & ~(page_size - 1);
        mprotect((void*)dev_name_page, page_size, PROT_READ | PROT_WRITE);
        if (is_ps2) {
            memcpy(dev_name, "PlayStation 2\0", 14);
        } else {
            memcpy(dev_name, "Xbox Controller", 16);
        }

        __android_log_print(ANDROID_LOG_INFO, "NFSU2",
            "Applied %s gamepad layout (DirectInput padObjects updated, LS/RS buttons bound to _ZN12GamepadInput9buttonForEi)",
            is_ps2 ? "PS2 Style" : "Xbox Default");
    }
}

JNIEXPORT void JNICALL Java_com_nfsu2_androidevolved_GameActivity_nativeGamepadLayout(
        JNIEnv *env, jclass clazz, jboolean console) {
    (void)env; (void)clazz;
    roam_apply_gamepad_layout(console == JNI_TRUE);
}

JNIEXPORT void JNICALL Java_io_mininxd_nfsu2_GameActivity_nativeGamepadLayout(
        JNIEnv *env, jclass clazz, jboolean console) {
    Java_com_nfsu2_androidevolved_GameActivity_nativeGamepadLayout(env, clazz, console);
}

/* =========================================================================
 * Custom Game Data Directory Redirect (libc FS GOT hooks on libnfsu2_android.so)
 * Prebuilt libnfsu2_android.so hardcodes "/storage/emulated/0/nfsu2".
 * Hooking its libc filesystem GOT slots transparently redirects all reads,
 * writes, saves, registry, and scripts to NFSU2_DATA_DIR / custom folder.
 * ========================================================================= */
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

static char s_fs_custom_dirs[2][PATH_MAX];
static _Atomic int s_fs_dir_idx = -1;
static _Atomic int s_fs_hooks_installed = 0;

static void fs_set_custom_dir(const char *dir) {
    if (!dir || !*dir) {
        atomic_store_explicit(&s_fs_dir_idx, -1, memory_order_release);
        return;
    }
    int cur = atomic_load_explicit(&s_fs_dir_idx, memory_order_relaxed);
    int next = (cur == 0) ? 1 : 0;
    size_t len = strlen(dir);
    while (len > 1 && dir[len - 1] == '/') len--;
    if (len >= PATH_MAX) len = PATH_MAX - 1;
    memcpy(s_fs_custom_dirs[next], dir, len);
    s_fs_custom_dirs[next][len] = '\0';
    atomic_store_explicit(&s_fs_dir_idx, next, memory_order_release);
}

static const char *fs_get_custom_dir(void) {
    int idx = atomic_load_explicit(&s_fs_dir_idx, memory_order_acquire);
    if (idx == 0 || idx == 1) {
        if (s_fs_custom_dirs[idx][0]) return s_fs_custom_dirs[idx];
    }
    const char *env = getenv("NFSU2_DATA_DIR");
    if (env && *env) return env;
    return NULL;
}

static const char *fs_remap_path(const char *path, char *buf, size_t bufsz, int *did_remap) {
    if (did_remap) *did_remap = 0;
    if (!path || path[0] != '/') return path;
    const char *custom = fs_get_custom_dir();
    if (!custom || !*custom) return path;

    static const char *const kPrefixes[2] = {
        "/storage/emulated/0/nfsu2",
        "/sdcard/nfsu2"
    };
    size_t clen = strlen(custom);
    while (clen > 1 && custom[clen - 1] == '/') clen--;

    for (int i = 0; i < 2; i++) {
        size_t plen = strlen(kPrefixes[i]);
        if (strncasecmp(path, kPrefixes[i], plen) == 0 &&
            (path[plen] == '\0' || path[plen] == '/')) {
            if (clen == plen && strcmp(custom, kPrefixes[i]) == 0) return path;
            const char *rest = path + plen;
            int n = snprintf(buf, bufsz, "%.*s%s", (int)clen, custom, rest);
            if (n > 0 && (size_t)n < bufsz) {
                if (did_remap) *did_remap = 1;
                return buf;
            }
        }
    }
    return path;
}

static int fs_alt_speed2_exe(const char *mapped, int variant, char *alt, size_t altsz) {
    if (!mapped) return 0;
    size_t len = strlen(mapped);
    if (len < 11 || strcmp(mapped + len - 11, "/SPEED2.EXE") != 0) return 0;
    const char *repl = (variant == 0) ? "/speed2.exe" : "/Speed2.exe";
    int n = snprintf(alt, altsz, "%.*s%s", (int)(len - 11), mapped, repl);
    return (n > 0 && (size_t)n < altsz);
}

static int (*s_orig_fs_access)(const char *, int) = NULL;
static FILE *(*s_orig_fs_fopen)(const char *, const char *) = NULL;
static int (*s_orig_fs_stat)(const char *, struct stat *) = NULL;
static DIR *(*s_orig_fs_opendir)(const char *) = NULL;
static int (*s_orig_fs_unlink)(const char *) = NULL;
static int (*s_orig_fs_rmdir)(const char *) = NULL;
static int (*s_orig_fs_rename)(const char *, const char *) = NULL;
static int (*s_orig_fs_mkdir)(const char *, mode_t) = NULL;
static int (*s_orig_fs_open_2)(const char *, int) = NULL;
static int (*s_orig_fs_open)(const char *, int, ...) = NULL;
static ssize_t (*s_orig_fs_readlink)(const char *, char *, size_t) = NULL;
static int (*s_orig_fs_remove)(const char *) = NULL;
static char *(*s_orig_fs_realpath)(const char *, char *) = NULL;
static int (*s_orig_fs_lstat)(const char *, struct stat *) = NULL;
static int (*s_orig_fs_symlink)(const char *, const char *) = NULL;
static int (*s_orig_fs_link)(const char *, const char *) = NULL;
static long (*s_orig_fs_pathconf)(const char *, int) = NULL;
static int (*s_orig_fs_chdir)(const char *) = NULL;
static int (*s_orig_fs_utimensat)(int, const char *, const struct timespec[2], int) = NULL;
static int (*s_orig_fs_fchmodat)(int, const char *, mode_t, int) = NULL;
static int (*s_orig_fs_openat)(int, const char *, int, ...) = NULL;
static int (*s_orig_fs_unlinkat)(int, const char *, int) = NULL;
static int (*s_orig_fs_truncate)(const char *, off_t) = NULL;
static int (*s_orig_fs_statvfs)(const char *, struct statvfs *) = NULL;

static int hook_fs_access(const char *path, int mode) {
    char buf[PATH_MAX], alt[PATH_MAX];
    int remapped = 0;
    const char *p = fs_remap_path(path, buf, sizeof buf, &remapped);
    int r = s_orig_fs_access(p, mode);
    if (r != 0 && errno == ENOENT) {
        for (int v = 0; v < 2; v++) {
            if (fs_alt_speed2_exe(p, v, alt, sizeof alt) && s_orig_fs_access(alt, mode) == 0) return 0;
        }
    }
    return r;
}

static FILE *hook_fs_fopen(const char *path, const char *mode) {
    char buf[PATH_MAX], alt[PATH_MAX];
    const char *p = fs_remap_path(path, buf, sizeof buf, NULL);
    FILE *f = s_orig_fs_fopen(p, mode);
    if (!f && errno == ENOENT) {
        for (int v = 0; v < 2; v++) {
            if (fs_alt_speed2_exe(p, v, alt, sizeof alt)) {
                f = s_orig_fs_fopen(alt, mode);
                if (f) return f;
            }
        }
    }
    return f;
}

static int hook_fs_stat(const char *path, struct stat *st) {
    char buf[PATH_MAX], alt[PATH_MAX];
    const char *p = fs_remap_path(path, buf, sizeof buf, NULL);
    int r = s_orig_fs_stat(p, st);
    if (r != 0 && errno == ENOENT) {
        for (int v = 0; v < 2; v++) {
            if (fs_alt_speed2_exe(p, v, alt, sizeof alt) && s_orig_fs_stat(alt, st) == 0) return 0;
        }
    }
    return r;
}

static DIR *hook_fs_opendir(const char *name) {
    char buf[PATH_MAX];
    return s_orig_fs_opendir(fs_remap_path(name, buf, sizeof buf, NULL));
}

static int hook_fs_unlink(const char *path) {
    char buf[PATH_MAX];
    return s_orig_fs_unlink(fs_remap_path(path, buf, sizeof buf, NULL));
}

static int hook_fs_rmdir(const char *path) {
    char buf[PATH_MAX];
    return s_orig_fs_rmdir(fs_remap_path(path, buf, sizeof buf, NULL));
}

static int hook_fs_rename(const char *oldpath, const char *newpath) {
    char b1[PATH_MAX], b2[PATH_MAX];
    return s_orig_fs_rename(fs_remap_path(oldpath, b1, sizeof b1, NULL),
                            fs_remap_path(newpath, b2, sizeof b2, NULL));
}

static int hook_fs_mkdir(const char *path, mode_t mode) {
    char buf[PATH_MAX];
    return s_orig_fs_mkdir(fs_remap_path(path, buf, sizeof buf, NULL), mode);
}

static int hook_fs_open_2(const char *path, int flags) {
    char buf[PATH_MAX], alt[PATH_MAX];
    const char *p = fs_remap_path(path, buf, sizeof buf, NULL);
    int fd = s_orig_fs_open_2(p, flags);
    if (fd < 0 && errno == ENOENT) {
        for (int v = 0; v < 2; v++) {
            if (fs_alt_speed2_exe(p, v, alt, sizeof alt)) {
                fd = s_orig_fs_open_2(alt, flags);
                if (fd >= 0) { trace_open(alt, fd, 0); return fd; }
            }
        }
    }
    int result_errno = errno;
    trace_open(p, fd, result_errno);
    errno = result_errno;
    return fd;
}
static int hook_fs_open(const char *path, int flags, ...) {
    mode_t mode = 0;
    int has_mode = (flags & O_CREAT) != 0;
#ifdef O_TMPFILE
    if ((flags & O_TMPFILE) == O_TMPFILE) has_mode = 1;
#endif
    if (has_mode) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, unsigned int);
        va_end(ap);
    }
    char buf[PATH_MAX], alt[PATH_MAX];
    const char *p = fs_remap_path(path, buf, sizeof buf, NULL);
    int fd = has_mode ? s_orig_fs_open(p, flags, mode) : s_orig_fs_open(p, flags);
    if (fd < 0 && errno == ENOENT && !has_mode) {
        for (int v = 0; v < 2; v++) {
            if (fs_alt_speed2_exe(p, v, alt, sizeof alt)) {
                fd = s_orig_fs_open(alt, flags);
                if (fd >= 0) { trace_open(alt, fd, 0); return fd; }
            }
        }
    }
    int result_errno = errno;
    trace_open(p, fd, result_errno);
    errno = result_errno;
    return fd;
}
static ssize_t hook_fs_readlink(const char *path, char *out, size_t bufsiz) {
    char buf[PATH_MAX];
    return s_orig_fs_readlink(fs_remap_path(path, buf, sizeof buf, NULL), out, bufsiz);
}

static int hook_fs_remove(const char *path) {
    char buf[PATH_MAX];
    return s_orig_fs_remove(fs_remap_path(path, buf, sizeof buf, NULL));
}

static char *hook_fs_realpath(const char *path, char *resolved) {
    char buf[PATH_MAX];
    return s_orig_fs_realpath(fs_remap_path(path, buf, sizeof buf, NULL), resolved);
}

static int hook_fs_lstat(const char *path, struct stat *st) {
    char buf[PATH_MAX], alt[PATH_MAX];
    const char *p = fs_remap_path(path, buf, sizeof buf, NULL);
    int r = s_orig_fs_lstat(p, st);
    if (r != 0 && errno == ENOENT) {
        for (int v = 0; v < 2; v++) {
            if (fs_alt_speed2_exe(p, v, alt, sizeof alt) && s_orig_fs_lstat(alt, st) == 0) return 0;
        }
    }
    return r;
}

static int hook_fs_symlink(const char *target, const char *linkpath) {
    char b1[PATH_MAX], b2[PATH_MAX];
    return s_orig_fs_symlink(fs_remap_path(target, b1, sizeof b1, NULL),
                             fs_remap_path(linkpath, b2, sizeof b2, NULL));
}

static int hook_fs_link(const char *oldpath, const char *newpath) {
    char b1[PATH_MAX], b2[PATH_MAX];
    return s_orig_fs_link(fs_remap_path(oldpath, b1, sizeof b1, NULL),
                          fs_remap_path(newpath, b2, sizeof b2, NULL));
}

static long hook_fs_pathconf(const char *path, int name) {
    char buf[PATH_MAX];
    return s_orig_fs_pathconf(fs_remap_path(path, buf, sizeof buf, NULL), name);
}

static int hook_fs_chdir(const char *path) {
    char buf[PATH_MAX];
    return s_orig_fs_chdir(fs_remap_path(path, buf, sizeof buf, NULL));
}

static int hook_fs_utimensat(int dirfd, const char *path, const struct timespec times[2], int flags) {
    char buf[PATH_MAX];
    return s_orig_fs_utimensat(dirfd, fs_remap_path(path, buf, sizeof buf, NULL), times, flags);
}

static int hook_fs_fchmodat(int dirfd, const char *path, mode_t mode, int flags) {
    char buf[PATH_MAX];
    return s_orig_fs_fchmodat(dirfd, fs_remap_path(path, buf, sizeof buf, NULL), mode, flags);
}

static int hook_fs_openat(int dirfd, const char *path, int flags, ...) {
    mode_t mode = 0;
    int has_mode = (flags & O_CREAT) != 0;
#ifdef O_TMPFILE
    if ((flags & O_TMPFILE) == O_TMPFILE) has_mode = 1;
#endif
    if (has_mode) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, unsigned int);
        va_end(ap);
    }
    char buf[PATH_MAX], alt[PATH_MAX];
    const char *p = fs_remap_path(path, buf, sizeof buf, NULL);
    int fd = has_mode ? s_orig_fs_openat(dirfd, p, flags, mode) : s_orig_fs_openat(dirfd, p, flags);
    if (fd < 0 && errno == ENOENT && !has_mode) {
        for (int v = 0; v < 2; v++) {
            if (fs_alt_speed2_exe(p, v, alt, sizeof alt)) {
                fd = s_orig_fs_openat(dirfd, alt, flags);
                if (fd >= 0) return fd;
            }
        }
    }
    return fd;
}

static int hook_fs_unlinkat(int dirfd, const char *path, int flags) {
    char buf[PATH_MAX];
    return s_orig_fs_unlinkat(dirfd, fs_remap_path(path, buf, sizeof buf, NULL), flags);
}

static int hook_fs_truncate(const char *path, off_t length) {
    char buf[PATH_MAX];
    return s_orig_fs_truncate(fs_remap_path(path, buf, sizeof buf, NULL), length);
}

static int hook_fs_statvfs(const char *path, struct statvfs *out) {
    char buf[PATH_MAX];
    return s_orig_fs_statvfs(fs_remap_path(path, buf, sizeof buf, NULL), out);
}

static void install_fs_redirect_hooks(void) {
    if (atomic_load(&s_fs_hooks_installed)) return;
    void *h = dlopen("libnfsu2_android.so", RTLD_NOLOAD | RTLD_GLOBAL);
    if (!h) h = dlopen("libnfsu2_android.so", RTLD_LAZY | RTLD_GLOBAL);
    void *sym = dlsym(h ? h : RTLD_DEFAULT, "recomp_lookup");
    if (!sym) sym = dlsym(h ? h : RTLD_DEFAULT, "g_mem_base");
    Dl_info dlinfo;
    if (!sym || !dladdr(sym, &dlinfo) || !dlinfo.dli_fbase) return;
    uintptr_t lib_base = (uintptr_t)dlinfo.dli_fbase;
    long page_sz = sysconf(_SC_PAGESIZE);
    if (page_sz <= 0) page_sz = 16384;

    struct {
        const char *name;
        uintptr_t got_off;
        void *hook;
        void **orig_out;
    } fs_hooks[] = {
        { "access",    0x97dd5f0u, (void *)hook_fs_access,    (void **)&s_orig_fs_access },
        { "fopen",     0x97dd7b0u, (void *)hook_fs_fopen,     (void **)&s_orig_fs_fopen },
        { "stat",      0x97dd7c8u, (void *)hook_fs_stat,      (void **)&s_orig_fs_stat },
        { "opendir",   0x97dd7d0u, (void *)hook_fs_opendir,   (void **)&s_orig_fs_opendir },
        { "unlink",    0x97dd9d8u, (void *)hook_fs_unlink,    (void **)&s_orig_fs_unlink },
        { "rmdir",     0x97dd9e0u, (void *)hook_fs_rmdir,     (void **)&s_orig_fs_rmdir },
        { "rename",    0x97dd9e8u, (void *)hook_fs_rename,    (void **)&s_orig_fs_rename },
        { "mkdir",     0x97dda70u, (void *)hook_fs_mkdir,     (void **)&s_orig_fs_mkdir },
        { "__open_2",  0x97dda78u, (void *)hook_fs_open_2,    (void **)&s_orig_fs_open_2 },
        { "open",      0x97dda80u, (void *)hook_fs_open,      (void **)&s_orig_fs_open },
        { "readlink",  0x97df088u, (void *)hook_fs_readlink,  (void **)&s_orig_fs_readlink },
        { "remove",    0x97e12b0u, (void *)hook_fs_remove,    (void **)&s_orig_fs_remove },
        { "realpath",  0x97e2118u, (void *)hook_fs_realpath,  (void **)&s_orig_fs_realpath },
        { "lstat",     0x97e2120u, (void *)hook_fs_lstat,     (void **)&s_orig_fs_lstat },
        { "symlink",   0x97e2128u, (void *)hook_fs_symlink,   (void **)&s_orig_fs_symlink },
        { "link",      0x97e2130u, (void *)hook_fs_link,      (void **)&s_orig_fs_link },
        { "pathconf",  0x97e2150u, (void *)hook_fs_pathconf,  (void **)&s_orig_fs_pathconf },
        { "chdir",     0x97e2160u, (void *)hook_fs_chdir,     (void **)&s_orig_fs_chdir },
        { "utimensat", 0x97e2168u, (void *)hook_fs_utimensat, (void **)&s_orig_fs_utimensat },
        { "fchmodat",  0x97e2170u, (void *)hook_fs_fchmodat,  (void **)&s_orig_fs_fchmodat },
        { "openat",    0x97e2178u, (void *)hook_fs_openat,    (void **)&s_orig_fs_openat },
        { "unlinkat",  0x97e2188u, (void *)hook_fs_unlinkat,  (void **)&s_orig_fs_unlinkat },
        { "truncate",  0x97e2190u, (void *)hook_fs_truncate,  (void **)&s_orig_fs_truncate },
        { "statvfs",   0x97e2198u, (void *)hook_fs_statvfs,   (void **)&s_orig_fs_statvfs },
    };

    int patched = 0;
    for (size_t i = 0; i < sizeof(fs_hooks) / sizeof(fs_hooks[0]); i++) {
        void **slot = (void **)(lib_base + fs_hooks[i].got_off);
        void *cur = *slot;
        if (!cur || cur == fs_hooks[i].hook) continue;
        uintptr_t gs = (uintptr_t)slot & ~((uintptr_t)page_sz - 1);
        uintptr_t ge = ((uintptr_t)(slot + 1) + (uintptr_t)page_sz - 1) & ~((uintptr_t)page_sz - 1);
        if (mprotect((void *)gs, ge - gs, PROT_READ | PROT_WRITE) == 0) {
            *fs_hooks[i].orig_out = cur;
            *slot = fs_hooks[i].hook;
            patched++;
        }
    }
    if (patched > 0) {
        install_loading_trace_hooks(h, lib_base, (size_t)page_sz);
        atomic_store(&s_fs_hooks_installed, 1);
        __android_log_print(ANDROID_LOG_INFO, "NFSU2-Hook",
            "Installed %d libc FS path-redirect GOT hooks on libnfsu2_android.so", patched);
    }
}

JNIEXPORT void JNICALL Java_io_mininxd_nfsu2_net_RoamNativeBridge_nativeSetGameDataDir(
        JNIEnv *env, jclass clazz, jstring jPath) {
    (void)clazz;
    if (env && jPath) {
        const char *p = (*env)->GetStringUTFChars(env, jPath, NULL);
        if (p) {
            fs_set_custom_dir(p);
            setenv("NFSU2_DATA_DIR", p, 1);
            __android_log_print(ANDROID_LOG_INFO, "NFSU2-Hook",
                "Configured custom game data directory: %s", p);
            (*env)->ReleaseStringUTFChars(env, jPath, p);
        }
    }
    install_fs_redirect_hooks();
}

__attribute__((constructor)) static void powervr_guard_ctor(void) {
    install_powervr_fault_guard();
    install_guest_null_fault_guard();
    install_fs_redirect_hooks();
    roam_apply_gamepad_layout(0);

    pthread_t th;
    if (pthread_create(&th, NULL, guest_null_page_guard_worker, NULL) == 0) {
        pthread_detach(th);
    }
}

JNIEXPORT void JNICALL Java_io_mininxd_nfsu2_GameActivity_nativeGpuDriver(
        JNIEnv *env, jclass clazz, jstring hooks, jstring temp, jstring directory, jstring library) {
    typedef void (*fn_gpu_driver)(JNIEnv*, jclass, jstring, jstring, jstring, jstring);
    static fn_gpu_driver s_gpu_driver = NULL;
    static int s_resolved = 0;
    if (!s_resolved) {
        s_resolved = 1;
        s_gpu_driver = (fn_gpu_driver)dlsym(RTLD_DEFAULT, "Java_com_nfsu2_androidevolved_GameActivity_nativeGpuDriver");
    }
    if (s_gpu_driver) {
        s_gpu_driver(env, clazz, hooks, temp, directory, library);
    }
    install_powervr_fault_guard();
}

JNIEXPORT void JNICALL Java_io_mininxd_nfsu2_GameActivity_nativeKeyNav(
        JNIEnv *env, jclass clazz, jint scan, jboolean down) {
    (void)env; (void)clazz;
    if (down && (scan == 0xcb || scan == 0xcd)) {
        roam_resolution_nav(scan == 0xcd ? 1 : -1);
    }
}

JNIEXPORT jfloat JNICALL Java_io_mininxd_nfsu2_net_RoamNativeBridge_nativeGetCarSpeed(
        JNIEnv *env, jclass clazz) {
    (void)env; (void)clazz;
    uint32_t car = get_driving_car();
    if (!car) return 0.0f;
    return get_car_speed_mps(car) * 3.6f;
}

JNIEXPORT jfloat JNICALL Java_io_mininxd_nfsu2_net_RoamNativeBridge_nativeGetCarSpeedKmH(
        JNIEnv *env, jclass clazz) {
    (void)env; (void)clazz;
    uint32_t car = get_driving_car();
    if (!car) return 0.0f;
    return get_car_speed_mps(car) * 3.6f;
}

JNIEXPORT jint JNICALL Java_io_mininxd_nfsu2_net_RoamNativeBridge_nativeGetCarNos(
        JNIEnv *env, jclass clazz) {
    (void)env; (void)clazz;
    uint32_t car = get_driving_car();
    if (!car || !g_p_mem_base || !*g_p_mem_base) return 0;
    uint32_t n = car + 0x40u;
    if (!rh_mem_committed(n + 0x414u, 16)) return 0;
    uint32_t full = MR32(n + 0x414u), left = MR32(n + 0x41cu);
    if (full == 0) return 0;
    return (jint)((left * 100u) / full);
}

JNIEXPORT jboolean JNICALL Java_io_mininxd_nfsu2_net_RoamNativeBridge_nativeIsNosActive(
        JNIEnv *env, jclass clazz) {
    (void)env; (void)clazz;
    uint32_t car = get_driving_car();
    if (!car || !g_p_mem_base || !*g_p_mem_base) return JNI_FALSE;
    uint32_t n = car + 0x40u;
    if (!rh_mem_committed(n + 0x420u, 4)) return JNI_FALSE;
    return (MR32(n + 0x420u) != 0) ? JNI_TRUE : JNI_FALSE;
}

#ifdef __cplusplus
}
#endif
