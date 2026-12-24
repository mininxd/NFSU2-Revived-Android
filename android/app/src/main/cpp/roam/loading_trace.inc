/* The game keeps drawing while it waits for the loader. Keep a bounded trace
 * independently of the presentation watchdog and the Android logcat buffer. */
#define LOAD_TRACE_ROWS 4096
#define LOAD_TRACE_WIDTH 192
#define LOAD_TRACE_FDS 1024
#define LOAD_TRACE_TAG "NFSU2-LoadTrace"

static pthread_mutex_t s_trace_lock = PTHREAD_MUTEX_INITIALIZER;
static char s_trace_rows[LOAD_TRACE_ROWS][LOAD_TRACE_WIDTH];
static uint64_t s_trace_count;
static _Atomic uint32_t s_trace_flow = 0xff;
static _Atomic bool s_trace_loading;
static struct TraceFile {
    uint64_t bytes;
    uint32_t reads;
    char path[96];
} s_trace_files[LOAD_TRACE_FDS];

static char *trace_row(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    char *row = s_trace_rows[s_trace_count % LOAD_TRACE_ROWS];
    snprintf(row, LOAD_TRACE_WIDTH, "%llu %lld.%03ld tid=%d ",
            (unsigned long long)++s_trace_count, (long long)now.tv_sec,
            now.tv_nsec / 1000000L, gettid());
    return row;
}

static void trace_event(bool logcat, const char *format, ...) {
    char detail[LOAD_TRACE_WIDTH];
    va_list args;
    va_start(args, format);
    vsnprintf(detail, sizeof(detail), format, args);
    va_end(args);
    pthread_mutex_lock(&s_trace_lock);
    char *row = trace_row();
    strncat(row, detail, LOAD_TRACE_WIDTH - strlen(row) - 1);
    pthread_mutex_unlock(&s_trace_lock);
    if (logcat) __android_log_write(ANDROID_LOG_INFO, LOAD_TRACE_TAG, detail);
}

static bool trace_transition(uint32_t flow) {
    return flow == 2 || flow == 4 || flow == 5 || flow == 7 || flow == 8;
}

static uint32_t trace_guest_word(uint32_t address) {
    return rh_mem_committed(address, 4) ? MR32(address) : 0;
}

static void trace_loading_state(uint32_t flow, uint32_t busy, uint32_t stream) {
    static uint32_t previous_busy, previous_stream, previous_job, previous_stage;
    uint32_t previous_flow = atomic_exchange_explicit(&s_trace_flow, flow, memory_order_relaxed);
    bool loading = trace_transition(flow);
    atomic_store_explicit(&s_trace_loading, loading, memory_order_relaxed);
    if (flow != previous_flow)
        trace_event(true, "flow %u -> %u busy=%u streamer=%u", previous_flow, flow, busy, stream);
    if (!loading) return;

    uint32_t job = trace_guest_word(0x008a32e8u);
    uint32_t stage = trace_guest_word(0x008654a8u);
    if (flow != previous_flow || busy != previous_busy || stream != previous_stream ||
            job != previous_job || stage != previous_stage) {
        trace_event(false, "loader flow=%u stage=%u busy=%u streamer=%u job=%08x completion=%08x",
                flow, stage, busy, stream, job, trace_guest_word(0x008a3288u));
        previous_busy = busy;
        previous_stream = stream;
        previous_job = job;
        previous_stage = stage;
    }
}

static recomp_func_t (*s_load_lookup)(uint32_t);

static void trace_callback(uint32_t target) {
    uint32_t stack = g_p_esp ? *g_p_esp : 0;
    trace_event(true, "callback %08x caller=%08x arg=%08x flow=%u", target,
            trace_guest_word(stack), trace_guest_word(stack + 4), atomic_load(&s_trace_flow));
}

#define TRACE_CALLBACK(name, address) \
    static recomp_func_t s_##name; \
    static void trace_##name(void) { trace_callback(address); s_##name(); }
TRACE_CALLBACK(race_resume, 0x00571150u)
TRACE_CALLBACK(race_ready, 0x005782f0u)
TRACE_CALLBACK(car_part_loaded, 0x00610a10u)
TRACE_CALLBACK(car_record_loaded, 0x00610a30u)
TRACE_CALLBACK(car_model_loaded, 0x00610a50u)
TRACE_CALLBACK(car_resource_loaded, 0x0063bd10u)
#undef TRACE_CALLBACK

static recomp_func_t trace_callback_lookup(uint32_t va) {
    recomp_func_t target = s_load_lookup(va);
    if (!target || !atomic_load_explicit(&s_trace_loading, memory_order_relaxed)) return target;
    switch (va) {
        case 0x00571150u: return target == s_race_resume ? trace_race_resume : target;
        case 0x005782f0u: return target == s_race_ready ? trace_race_ready : target;
        case 0x00610a10u: return target == s_car_part_loaded ? trace_car_part_loaded : target;
        case 0x00610a30u: return target == s_car_record_loaded ? trace_car_record_loaded : target;
        case 0x00610a50u: return target == s_car_model_loaded ? trace_car_model_loaded : target;
        case 0x0063bd10u: return target == s_car_resource_loaded ? trace_car_resource_loaded : target;
        default: return target;
    }
}

static void trace_open(const char *path, int fd, int error) {
    if (!path || (!atomic_load_explicit(&s_trace_loading, memory_order_relaxed))) return;
    const char *relative = strcasestr(path, "/cars/");
    if (!relative) relative = strcasestr(path, "/tracks/");
    if (!relative) relative = strcasestr(path, "/global/");
    if (!relative) return;
    if (fd >= 0 && fd < LOAD_TRACE_FDS) {
        pthread_mutex_lock(&s_trace_lock);
        struct TraceFile *file = &s_trace_files[fd];
        *file = (struct TraceFile){0};
        snprintf(file->path, sizeof(file->path), "%s", relative + 1);
        pthread_mutex_unlock(&s_trace_lock);
    }
    trace_event(false, "open fd=%d errno=%d %s", fd, fd < 0 ? error : 0, relative + 1);
}

static ssize_t (*s_load_read)(int, void *, size_t, size_t);
static int (*s_load_close)(int);

static ssize_t trace_read(int fd, void *buffer, size_t size, size_t capacity) {
    struct TraceFile *file = fd >= 0 && fd < LOAD_TRACE_FDS ? &s_trace_files[fd] : NULL;
    bool first = false;
    if (file) {
        pthread_mutex_lock(&s_trace_lock);
        if (file->path[0]) first = file->reads++ == 0;
        pthread_mutex_unlock(&s_trace_lock);
    }
    if (first) trace_event(false, "read begin fd=%d requested=%zu", fd, size);

    ssize_t result = s_load_read(fd, buffer, size, capacity);
    int error = errno;
    if (file) {
        bool tracked;
        pthread_mutex_lock(&s_trace_lock);
        tracked = file->path[0] != '\0';
        if (tracked && result > 0) file->bytes += (uint64_t)result;
        pthread_mutex_unlock(&s_trace_lock);
        if (tracked && (first || result < 0 || (size_t)result < size))
            trace_event(false, "read end fd=%d requested=%zu actual=%zd errno=%d",
                    fd, size, result, result < 0 ? error : 0);
    }
    errno = error;
    return result;
}

static int trace_close(int fd) {
    if (fd >= 0 && fd < LOAD_TRACE_FDS) {
        pthread_mutex_lock(&s_trace_lock);
        struct TraceFile file = s_trace_files[fd];
        s_trace_files[fd].path[0] = '\0';
        pthread_mutex_unlock(&s_trace_lock);
        if (file.path[0])
            trace_event(false, "close fd=%d reads=%u bytes=%llu %s",
                    fd, file.reads, (unsigned long long)file.bytes, file.path);
    }
    return s_load_close(fd);
}

static void install_loading_trace_hooks(void *library, uintptr_t base, size_t page_size) {
    if (!library) return;
    const struct {
        const char *symbol;
        uintptr_t offset;
        void *hook;
        void **original;
    } hooks[] = {
        {"recomp_lookup", 0x97dd490u, (void *)trace_callback_lookup, (void **)&s_load_lookup},
        {"__read_chk", 0x97dda90u, (void *)trace_read, (void **)&s_load_read},
        {"close", 0x97ddb50u, (void *)trace_close, (void **)&s_load_close},
    };
    void **lookup = (void **)(base + hooks[0].offset);
    if (*lookup != dlsym(library, hooks[0].symbol)) return;
    s_load_lookup = (recomp_func_t (*)(uint32_t))*lookup;
    if (!s_load_lookup) return;

    s_race_resume = s_load_lookup(0x00571150u);
    s_race_ready = s_load_lookup(0x005782f0u);
    s_car_part_loaded = s_load_lookup(0x00610a10u);
    s_car_record_loaded = s_load_lookup(0x00610a30u);
    s_car_model_loaded = s_load_lookup(0x00610a50u);
    s_car_resource_loaded = s_load_lookup(0x0063bd10u);
    for (size_t i = 0; i < sizeof(hooks) / sizeof(hooks[0]); ++i) {
        void **slot = (void **)(base + hooks[i].offset);
        void *original = dlsym(library, hooks[i].symbol);
        if (!original || *slot != original) continue;
        uintptr_t page = (uintptr_t)slot & ~((uintptr_t)page_size - 1);
        if (mprotect((void *)page, page_size, PROT_READ | PROT_WRITE) != 0) continue;
        *hooks[i].original = original;
        *slot = hooks[i].hook;
        trace_event(true, "probe installed: %s", hooks[i].symbol);
    }
    trace_event(true, "callback targets: race=%d ready=%d part=%d record=%d model=%d pack=%d",
            s_race_resume != NULL, s_race_ready != NULL, s_car_part_loaded != NULL,
            s_car_record_loaded != NULL, s_car_model_loaded != NULL, s_car_resource_loaded != NULL);
}

JNIEXPORT jstring JNICALL Java_io_mininxd_nfsu2_net_RoamNativeBridge_nativeLoadingTrace(
        JNIEnv *env, jclass clazz) {
    if (pthread_mutex_trylock(&s_trace_lock) != 0) return NULL;
    uint64_t count = s_trace_count;
    uint64_t start = count > LOAD_TRACE_ROWS ? count - LOAD_TRACE_ROWS : 0;
    size_t capacity = 128 + (size_t)(count - start) * LOAD_TRACE_WIDTH;
    char *body = count ? malloc(capacity) : NULL;
    if (body) {
        size_t pos = (size_t)snprintf(body, capacity,
                "Discarded older events: %llu\nSequence | monotonic seconds | thread | event\n",
                (unsigned long long)start);
        for (uint64_t i = start; i < count; ++i)
            pos += (size_t)snprintf(body + pos, capacity - pos, "%s\n",
                    s_trace_rows[i % LOAD_TRACE_ROWS]);
    }
    pthread_mutex_unlock(&s_trace_lock);
    jstring result = body ? (*env)->NewStringUTF(env, body) : NULL;
    free(body);
    return result;
}
