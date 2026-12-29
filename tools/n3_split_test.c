/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Can the video decoder run in a program of its own? One program owns the picture buffers (as the one with the screen would),
 * another gets them as file descriptors and fills them. Measures what the second program costs, and how long the video stops
 * when only the decoder's program is started again. No radio, no screen, nothing written to storage.
 *
 *   split_test users                 who has a video decoder open
 *   split_test share                 the buffers and the wake-up time alone: no decoder
 *   split_test one FILE.h265         the decoder in this program, as fpvos_view has it
 *   split_test two FILE.h265 [N]     in another program, started N times one after the other, never two at once
 *
 * FILE.h265: Annex B with an access unit delimiter before every picture, no B frames.
 * Not part of any build. By hand, from the repository:
 *   aarch64-linux-android30-clang -O2 -std=gnu11 -Wall -Wextra -o split_test tools/n3_split_test.c -ldl -rdynamic
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "../include/fpvos_sps.h"

/* The library's structures, as in service/video_out.c */
#define N_STRM   8
#define N_FRAME  12
#define N_MEM    (N_FRAME + N_STRM)
#define STRM_SZ  (1u << 20)
#define U32(p, o) (*(uint32_t *)((uint8_t *)(p) + (o)))
#define U64(p, o) (*(uint64_t *)((uint8_t *)(p) + (o)))
#define PTR(p, o) (*(void **)((uint8_t *)(p) + (o)))
typedef struct { const char *name; void *attach, *detach, *rsv; } hal_dev_t;
typedef struct __attribute__((packed)) {
    uint32_t codec, one;
    void *strm_empty, *frame_start, *frame_full, *error, *user[4];
    uint8_t pad[0x50 - 72];
} open_cfg_t;
typedef struct { void **frames, **strms; uint32_t nframes, nstrm; } pool_t;
typedef struct __attribute__((packed)) {
    uint64_t z0, z1;
    pool_t *pool;
    uint32_t scale_w, scale_h, stride_align, flag24;
    uint8_t no_reorder, pad29[3];
    uint32_t val2c;
} start_cfg_t;

static struct {
    int (*initialize)(hal_dev_t *);
    int (*open)(const char *, void *, void **);
    int (*start)(void *, void *);
    int (*alloc)(void *, void **, uint32_t, uint32_t, uint32_t, uint32_t);
    int (*map)(void *, void **);
    int (*get_fd)(void *, int *);
    int (*import_fd)(void *, void **, int);
    int (*sync)(void *, uint32_t);
    int (*decstrm)(void *, void *);
} H;
static void *g_ion;

/* The codec library's debug log, left out as in service/video_out.c: it cannot open its folder */
#define HUB_STUB(name) int name(void); int name(void) { return 0; }
HUB_STUB(debug_hub_init)
HUB_STUB(debug_hub_deinit)
HUB_STUB(debug_hub_set_dump_enable)
HUB_STUB(debug_hub_set_dump_disable)
HUB_STUB(debug_hub_dump_debuggerd)
HUB_STUB(debug_hub_dump_frame_buffer)
HUB_STUB(debug_hub_dump_stream_buffer)

static uint64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}
#define DIE(...) do { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); _exit(1); } while (0)

static void hal(int decoder) {
    void *h = dlopen("libduml_hal.so", RTLD_NOW | RTLD_GLOBAL), *v = dlopen("libduml_vcodec.so", RTLD_NOW | RTLD_GLOBAL);
    if (!h || !v) DIE("dlopen: %s", dlerror());
#define SYM(l, f, n) do { void *p = dlsym(l, n); if (!p) DIE("missing %s", n); memcpy(&H.f, &p, sizeof p); } while (0)
    SYM(h, initialize, "duss_hal_initialize");
    SYM(h, open, "duss_hal_device_open");
    SYM(h, start, "duss_hal_device_start");
    SYM(h, alloc, "duss_hal_mem_alloc");
    SYM(h, map, "duss_hal_mem_map");
    SYM(h, get_fd, "duss_hal_mem_get_fd");
    SYM(h, import_fd, "duss_hal_mem_import_fd");
    SYM(h, sync, "duss_hal_mem_sync");
    SYM(v, decstrm, "duss_hal_vdec_decstrm");
    static hal_dev_t dev[3];
    int n = 0;
    dev[n++] = (hal_dev_t){ "/dev/ion0", dlsym(h, "duss_hal_attach_ion_mem"), dlsym(h, "duss_hal_detach_ion_mem"), NULL };
    if (decoder) dev[n++] = (hal_dev_t){ "/dev/vdec0", dlsym(v, "duss_hal_attach_vdec"), dlsym(v, "duss_hal_detach_vdec"), NULL };
    for (int i = 0; i < n; i++) if (!dev[i].attach || !dev[i].detach) DIE("missing attach for %s", dev[i].name);
    if (H.initialize(dev) != 0) DIE("duss_hal_initialize failed");
    uint32_t zero = 0;
    if (H.open("/dev/ion0", &zero, &g_ion) != 0 || H.start(g_ion, &zero) != 0) DIE("/dev/ion0 failed");
}

/* ---- messages between the two sides ---- */
enum { M_READY, M_SUBMIT, M_RETURN, M_QUIT, M_EMPTY, M_FRAME, M_ERROR, M_PING };
typedef struct { uint32_t what, idx, a, b; uint64_t pts; } msg_t;
typedef struct { int w, h, stride; uint32_t fsize; } shape_t;

static int sendm(int s, const msg_t *m) { return send(s, m, sizeof *m, MSG_NOSIGNAL) == (ssize_t)sizeof *m ? 0 : -1; }
static int recvm(int s, msg_t *m) {
    ssize_t r;
    while ((r = recv(s, m, sizeof *m, 0)) < 0 && errno == EINTR) { }
    return r == (ssize_t)sizeof *m ? 0 : -1;
}

static void send_shape(int s, const shape_t *sh, const int *fds) {
    char ctl[CMSG_SPACE(N_MEM * sizeof(int))] = { 0 };
    struct iovec io = { (void *)(uintptr_t)sh, sizeof *sh };
    struct msghdr mh = { .msg_iov = &io, .msg_iovlen = 1, .msg_control = ctl, .msg_controllen = sizeof ctl };
    struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
    c->cmsg_level = SOL_SOCKET, c->cmsg_type = SCM_RIGHTS, c->cmsg_len = CMSG_LEN(N_MEM * sizeof(int));
    memcpy(CMSG_DATA(c), fds, N_MEM * sizeof(int));
    if (sendmsg(s, &mh, MSG_NOSIGNAL) < 0) DIE("sendmsg: %s", strerror(errno));
}
static void recv_shape(int s, shape_t *sh, int *fds) {
    char ctl[CMSG_SPACE(N_MEM * sizeof(int))] = { 0 };
    struct iovec io = { sh, sizeof *sh };
    struct msghdr mh = { .msg_iov = &io, .msg_iovlen = 1, .msg_control = ctl, .msg_controllen = sizeof ctl };
    if (recvmsg(s, &mh, 0) != (ssize_t)sizeof *sh) DIE("recvmsg: %s", strerror(errno));
    struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
    if (!c || c->cmsg_type != SCM_RIGHTS || c->cmsg_len != CMSG_LEN(N_MEM * sizeof(int))) DIE("no descriptors came");
    memcpy(fds, CMSG_DATA(c), N_MEM * sizeof(int));
}

/* ---- the buffers ---- */
static void *g_mem[N_MEM], *g_va[N_MEM]; /* pictures, then stream buffers */

static void own_buffers(const shape_t *sh, int *fds) {
    for (int i = 0; i < N_MEM; i++) {
        if (H.alloc(g_ion, &g_mem[i], i < N_FRAME ? sh->fsize : STRM_SZ, 0x80, 0, 0) != 0 || H.map(g_mem[i], &g_va[i]) != 0 || !g_va[i])
            DIE("buffer %d: no memory", i);
        if (H.get_fd(g_mem[i], &fds[i]) != 0 || fds[i] < 0) DIE("buffer %d: no descriptor", i);
    }
}
static void import_buffers(const int *fds) {
    for (int i = 0; i < N_MEM; i++) {
        const int r = H.import_fd(g_ion, &g_mem[i], fds[i]);
        if (r != 0) DIE("buffer %d: import failed: %d", i, r);
    }
}

/* ---- the decoder side ---- */
static struct { void *vdec, *frame[N_FRAME], *strm[N_STRM]; pool_t pool; } D;
static void (*g_emit)(const msg_t *);

static int cb_empty(void *u, void *d) {
    (void)u;
    for (uint32_t i = 0; i < N_STRM; i++) if (D.strm[i] == d) g_emit(&(msg_t){ .what = M_EMPTY, .idx = i });
    return 0;
}
static int cb_start(void *u, void *d) { (void)u; (void)d; return 0; }
static int cb_full(void *u, void *d) {
    (void)u;
    for (uint32_t i = 0; i < N_FRAME; i++)
        if (D.frame[i] == d) g_emit(&(msg_t){ .what = M_FRAME, .idx = i, .a = U32(d, 0x50), .b = U32(d, 0x6c), .pts = U64(d, 0x30) });
    return 0;
}
static int cb_error(void *u, int code) { (void)u; g_emit(&(msg_t){ .what = M_ERROR, .a = (uint32_t)code }); return 0; }

static int give(uint32_t i) {
    void *f = D.frame[i], *req[2] = { f, NULL };
    U32(f, 0x50) = U32(f, 0x6c) = 0;
    U64(f, 0x30) = 0;
    return H.decstrm(D.vdec, req);
}
static void decoder_up(const shape_t *sh) {
    for (int i = 0; i < N_FRAME; i++) {
        void *f = D.frame[i] = calloc(1, 0x330);
        PTR(f, 0x20) = g_mem[i];
        U32(f, 0x28) = 2;
        U32(f, 0x38) = (uint32_t)sh->w, U32(f, 0x3c) = (uint32_t)sh->h;
        U32(f, 0x40) = U32(f, 0x5c) = (uint32_t)sh->stride;
        U32(f, 0x4c) = (uint32_t)sh->h;
        U32(f, 0x60) = (uint32_t)(sh->h * sh->stride);
        U32(f, 0x68) = (uint32_t)(sh->h / 2);
        U32(f, 0xb0) = 2;
    }
    for (int i = 0; i < N_STRM; i++) {
        void *s = D.strm[i] = calloc(1, 0x1c8);
        PTR(s, 0x20) = g_mem[N_FRAME + i];
        U32(s, 0x30) = (uint32_t)sh->w, U32(s, 0x34) = (uint32_t)sh->h;
    }
    open_cfg_t oc = { .codec = 1, .one = 1, .strm_empty = (void *)cb_empty, .frame_start = (void *)cb_start, .frame_full = (void *)cb_full, .error = (void *)cb_error };
    if (H.open("/dev/vdec0", &oc, &D.vdec) != 0) DIE("/dev/vdec0: open failed");
    D.pool = (pool_t){ D.frame, D.strm, N_FRAME, N_STRM };
    start_cfg_t sc = { .pool = &D.pool, .stride_align = 256, .no_reorder = 1 };
    if (H.start(D.vdec, &sc) != 0) DIE("/dev/vdec0: start failed");
    for (uint32_t i = 0; i < N_FRAME; i++) if (give(i) != 0) DIE("a picture buffer was refused");
}
static int decoder_do(const msg_t *m) {
    if (m->what == M_RETURN) return give(m->idx);
    void *s = D.strm[m->idx], *req[2] = { NULL, s };
    U32(s, 0x40) = m->a;
    U64(s, 0x1c0) = m->pts;
    return H.decstrm(D.vdec, req);
}

static int g_sock = -1;
static void emit_socket(const msg_t *m) { (void)sendm(g_sock, m); }

static int child_main(int sock, int decoder) {
    (void)prctl(PR_SET_PDEATHSIG, SIGKILL);
    g_sock = sock;
    shape_t sh;
    int fds[N_MEM];
    recv_shape(sock, &sh, fds);
    hal(decoder);
    import_buffers(fds);
    msg_t m;
    if (!decoder) {
        for (int i = 0; i < N_FRAME; i++) {
            if (H.map(g_mem[i], &g_va[i]) != 0 || !g_va[i]) { /* the descriptor itself, then */
                printf("child: the library does not map an imported buffer: mapped by hand\n");
                g_va[i] = mmap(NULL, sh.fsize, PROT_READ | PROT_WRITE, MAP_SHARED, fds[i], 0);
                if (g_va[i] == MAP_FAILED) DIE("child: mmap: %s", strerror(errno));
            }
            for (uint32_t k = 0; k < sh.fsize / 4; k += 64) ((volatile uint32_t *)g_va[i])[k] = 0x5a000000u + (uint32_t)i * 0x100000u + k;
            (void)H.sync(g_mem[i], 1);
        }
    } else {
        g_emit = emit_socket;
        decoder_up(&sh);
    }
    (void)sendm(sock, &(msg_t){ .what = M_READY });
    while (recvm(sock, &m) == 0 && m.what != M_QUIT) {
        if (m.what == M_PING) (void)sendm(sock, &m);
        else if (decoder && decoder_do(&m) != 0) (void)sendm(sock, &(msg_t){ .what = M_ERROR, .a = 0xbad });
    }
    fflush(stdout);
    _exit(0); /* as fpvos_view: the kernel takes the decoder back */
}

static pid_t child_up(const shape_t *sh, const int *fds, int decoder, int *sock) {
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) != 0) DIE("socketpair");
    const pid_t p = fork();
    if (p == 0) {
        char a[16];
        snprintf(a, sizeof a, "%d", sv[1]);
        close(sv[0]);
        execl("/proc/self/exe", "split_test", decoder ? "-decode" : "-share", a, (char *)NULL);
        _exit(127);
    }
    close(sv[1]);
    (void)fcntl(sv[0], F_SETFD, FD_CLOEXEC);
    struct timeval tv = { .tv_sec = 5 };
    (void)setsockopt(sv[0], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    send_shape(sv[0], sh, fds);
    *sock = sv[0];
    return p;
}

/* ---- figures ---- */
static int cmp_u32(const void *a, const void *b) { return *(const uint32_t *)a < *(const uint32_t *)b ? -1 : *(const uint32_t *)a > *(const uint32_t *)b; }
static void figures(const char *what, uint32_t *v, int n) {
    if (n == 0) { printf("%s: nothing measured\n", what); return; }
    qsort(v, (size_t)n, sizeof *v, cmp_u32);
    printf("%s: median %.2f ms, 90%% %.2f, 99%% %.2f, worst %.2f (%d)\n", what, v[n / 2] / 1e3, v[n * 9 / 10] / 1e3, v[n * 99 / 100] / 1e3, v[n - 1] / 1e3, n);
}

/* adb's shell may not look into DJI's processes: "nobody" says nothing about them. */
static int users(void) {
    DIR *p = opendir("/proc");
    struct dirent *e;
    int found = 0;
    while (p && (e = readdir(p))) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        char d[300], l[600], t[128], name[64] = "?";
        snprintf(d, sizeof d, "/proc/%s/fd", e->d_name);
        DIR *f = opendir(d);
        struct dirent *g;
        while (f && (g = readdir(f))) {
            snprintf(l, sizeof l, "%s/%s", d, g->d_name);
            const ssize_t n = readlink(l, t, sizeof t - 1);
            if (n <= 0) continue;
            t[n] = 0;
            if (!strstr(t, "hantrodec") && !strstr(t, "hx280") && !strstr(t, "vdec") && !strstr(t, "vc_dec") && !strstr(t, "vc8000")) continue;
            snprintf(l, sizeof l, "/proc/%s/comm", e->d_name);
            FILE *c = fopen(l, "r");
            if (c) { if (fgets(name, sizeof name, c)) name[strcspn(name, "\n")] = 0; fclose(c); }
            printf("decoder open: %s in %s\n", t, name);
            found++;
        }
        if (f) closedir(f);
    }
    if (p) closedir(p);
    if (!found) printf("decoder open: nobody\n");
    return 0;
}

static int share_main(void) {
    const shape_t sh = { 1920, 1080, 2048, (2048u * 1088u * 3u / 2u + 4096u) & ~4095u };
    int fds[N_MEM], s;
    hal(0);
    own_buffers(&sh, fds);
    const pid_t p = child_up(&sh, fds, 0, &s);
    msg_t m;
    if (recvm(s, &m) != 0 || m.what != M_READY) DIE("share: the other program did not get ready");
    uint32_t wrong = 0;
    for (int i = 0; i < N_FRAME; i++) {
        (void)H.sync(g_mem[i], 2);
        for (uint32_t k = 0; k < sh.fsize / 4; k += 64) wrong += ((volatile uint32_t *)g_va[i])[k] != 0x5a000000u + (uint32_t)i * 0x100000u + k;
    }
    printf("share: %d buffers written there and read here: %u of %u words wrong\n", N_FRAME, wrong, N_FRAME * ((sh.fsize / 4 + 63) / 64));
    enum { N = 600 };
    static uint32_t rt[N];
    int n = 0;
    for (; n < N; n++) { /* spaced as pictures are, so that the cores fall asleep in between */
        const uint64_t t = now_us();
        m = (msg_t){ .what = M_PING };
        if (sendm(s, &m) != 0 || recvm(s, &m) != 0) break;
        rt[n] = (uint32_t)(now_us() - t);
        usleep(16000);
    }
    figures("share: there and back", rt, n);
    (void)sendm(s, &(msg_t){ .what = M_QUIT });
    (void)waitpid(p, NULL, 0);
    return wrong || n < N;
}

/* ---- decoding ---- */
#define MAX_AU 4000
static struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int busy[N_STRM], q[N_FRAME * 2], qn, stop, sock, two;
    uint32_t q_pic[N_FRAME * 2];
    uint32_t lat[MAX_AU], n, errors, partial;
    uint64_t hash, first_us;
    shape_t sh;
} P = { .mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };

static void command(const msg_t *m) {
    if ((P.two ? sendm(P.sock, m) : decoder_do(m)) != 0) __atomic_add_fetch(&P.errors, 1, __ATOMIC_RELAXED);
}
static void on_event(const msg_t *m) {
    const uint64_t t = now_us();
    pthread_mutex_lock(&P.mu);
    if (m->what == M_EMPTY) P.busy[m->idx] = 0;
    else if (m->what == M_ERROR) P.errors++;
    else if (m->what == M_FRAME) {
        const int picture = m->pts != 0;
        if (picture) {
            if (!m->a || !m->b) P.partial++;
            if (!P.first_us) P.first_us = t;
            if (P.n < MAX_AU) P.lat[P.n++] = (uint32_t)(t - m->pts);
        }
        if (P.qn < N_FRAME * 2) P.q_pic[P.qn] = (uint32_t)picture, P.q[P.qn++] = (int)m->idx;
    }
    pthread_cond_broadcast(&P.cv);
    pthread_mutex_unlock(&P.mu);
}
static void *reader(void *arg) {
    (void)arg;
    msg_t m;
    for (;;) {
        if (recvm(P.sock, &m) == 0) on_event(&m);
        else if (errno != EAGAIN || __atomic_load_n(&P.stop, __ATOMIC_RELAXED)) return NULL;
    }
}
/* Looks at each picture through this program's own mapping, then gives the buffer back */
static void *returner(void *arg) {
    (void)arg;
    pthread_mutex_lock(&P.mu);
    for (;;) {
        while (!P.qn && !P.stop) pthread_cond_wait(&P.cv, &P.mu);
        if (P.stop) break;
        const int i = P.q[0];
        const uint32_t pic = P.q_pic[0];
        P.qn--;
        memmove(P.q, P.q + 1, (size_t)P.qn * sizeof P.q[0]);
        memmove(P.q_pic, P.q_pic + 1, (size_t)P.qn * sizeof P.q_pic[0]);
        pthread_mutex_unlock(&P.mu);
        uint64_t h = P.hash;
        for (int y = 8; pic && y < P.sh.h; y += P.sh.h / 12) {
            const uint32_t *row = (const uint32_t *)((const uint8_t *)g_va[i] + (size_t)y * (size_t)P.sh.stride);
            for (int x = 0; x < P.sh.w / 4; x += 4) h = (h ^ row[x]) * 1099511628211ull;
        }
        command(&(msg_t){ .what = M_RETURN, .idx = (uint32_t)i });
        pthread_mutex_lock(&P.mu);
        P.hash = h;
    }
    pthread_mutex_unlock(&P.mu);
    return NULL;
}

static uint8_t *g_file;
static size_t g_len, g_au[MAX_AU + 1];
static int g_aus;
static void load(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) DIE("%s: %s", path, strerror(errno));
    fseek(f, 0, SEEK_END);
    g_len = (size_t)ftell(f);
    rewind(f);
    g_file = malloc(g_len);
    if (!g_file || fread(g_file, 1, g_len, f) != g_len) DIE("%s: read", path);
    fclose(f);
    for (size_t i = 0; i + 5 < g_len && g_aus < MAX_AU; i++) /* delimiters: NAL type 35 */
        if (!g_file[i] && !g_file[i + 1] && !g_file[i + 2] && g_file[i + 3] == 1 && ((g_file[i + 4] >> 1) & 63) == 35) g_au[g_aus++] = i;
    if (!g_aus) DIE("%s: no access unit delimiters", path);
    g_au[g_aus] = g_len;
}

static void run_once(const char *what, const int *fds, uint64_t *last_end) {
    memset(P.busy, 0, sizeof P.busy);
    P.qn = P.stop = 0, P.n = P.errors = P.partial = 0, P.first_us = 0, P.hash = 14695981039346656037ull;
    pid_t child = 0;
    pthread_t rd, ret;
    const uint64_t t0 = now_us();
    if (P.two) {
        msg_t m;
        child = child_up(&P.sh, fds, 1, &P.sock);
        do {
            if (recvm(P.sock, &m) != 0) DIE("%s: the decoder's program did not get ready", what);
            if (m.what != M_READY) on_event(&m);
        } while (m.what != M_READY);
        if (pthread_create(&rd, NULL, reader, NULL) != 0) DIE("thread");
    } else {
        g_emit = on_event;
        decoder_up(&P.sh);
    }
    const uint64_t up = now_us();
    if (pthread_create(&ret, NULL, returner, NULL) != 0) DIE("thread");
    uint64_t due = now_us();
    int refused = 0;
    for (int k = 0; k < g_aus; k++, due += 16667) {
        const uint64_t t = now_us();
        if (due > t) usleep((useconds_t)(due - t));
        const size_t len = g_au[k + 1] - g_au[k];
        int idx = -1;
        pthread_mutex_lock(&P.mu);
        for (int i = 0; i < N_STRM && idx < 0; i++) if (!P.busy[i]) idx = i;
        if (idx >= 0) P.busy[idx] = 1;
        pthread_mutex_unlock(&P.mu);
        if (idx < 0 || len > STRM_SZ) { refused++; continue; }
        const uint64_t pts = now_us();
        memcpy(g_va[N_FRAME + idx], g_file + g_au[k], len);
        command(&(msg_t){ .what = M_SUBMIT, .idx = (uint32_t)idx, .a = (uint32_t)len, .pts = pts });
    }
    usleep(300000);
    pthread_mutex_lock(&P.mu);
    P.stop = 1;
    pthread_cond_broadcast(&P.cv);
    pthread_mutex_unlock(&P.mu);
    pthread_join(ret, NULL);
    printf("%s: %d sent, %d refused, %u pictures (%u damaged), %u errors, contents %016llx\n", what, g_aus, refused, P.n, P.partial, P.errors, (unsigned long long)P.hash);
    printf("%s: ready after %.1f ms, first picture after %.1f ms\n", what, (up - t0) / 1e3, P.first_us ? (P.first_us - t0) / 1e3 : 0.0);
    if (*last_end) printf("%s: no picture for %.1f ms, from the end of the one before\n", what, P.first_us ? (P.first_us - *last_end) / 1e3 : 0.0);
    figures(what, P.lat, (int)P.n);
    *last_end = now_us();
    if (P.two) {
        (void)sendm(P.sock, &(msg_t){ .what = M_QUIT });
        int st;
        (void)waitpid(child, &st, 0); /* gone altogether before another one opens the decoder */
        (void)shutdown(P.sock, SHUT_RDWR);
        pthread_join(rd, NULL);
        close(P.sock);
        printf("%s: it was gone after %.1f ms\n", what, (now_us() - *last_end) / 1e3);
    }
    fflush(stdout);
}

int main(int argc, char **argv) {
    if (argc == 3 && (!strcmp(argv[1], "-share") || !strcmp(argv[1], "-decode"))) return child_main(atoi(argv[2]), argv[1][1] == 'd');
    alarm(90); /* whatever hangs */
    if (argc == 2 && !strcmp(argv[1], "users")) return users();
    if (argc == 2 && !strcmp(argv[1], "share")) return share_main();
    if (argc < 3 || (strcmp(argv[1], "one") && strcmp(argv[1], "two"))) DIE("users | share | one FILE | two FILE [times]");
    P.two = !strcmp(argv[1], "two");
    int times = P.two && argc > 3 ? atoi(argv[3]) : 1;
    if (times < 1 || times > 5) DIE("1 to 5 times");
    load(argv[2]);
    int w, h;
    if (!fpvos_hevc_size(g_file + g_au[0], g_au[1] - g_au[0], &w, &h)) DIE("no picture size in the stream");
    const int stride = (w + 255) & ~255, h16 = (h + 15) & ~15;
    P.sh = (shape_t){ w, h, stride, ((uint32_t)(stride * h16 * 3 / 2) + 4096u + 4095u) & ~4095u };
    printf("%s: %dx%d, %d pictures\n", argv[1], w, h, g_aus);
    int fds[N_MEM];
    hal(!P.two);
    own_buffers(&P.sh, fds);
    uint64_t end = 0;
    for (int i = 0; i < times; i++) run_once(argv[1], fds, &end);
    fflush(stdout);
    _exit(0);
}
