/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Where the goggles' CPU time goes: per core, per process and thread, per interrupt, over about a minute. Run it once idle
 * and once linked, then compare. The method (differences of /proc counters) is that of OpenOFDM's cpu_account.h; the code
 * is not. Reads /proc and /sys only, at normal priority, and looks at the threads every 5 s; its own share is printed.
 *
 * Percentages are of ONE core. They depend on the clock the core ran at, so that is printed too.
 * A thread that starts and ends between two looks is missed: its time still shows in the core's figure.
 *
 * Not part of any build (mod.json names its sources). By hand, from the repository:
 *   $NDK/toolchains/llvm/prebuilt/windows-x86_64/bin/aarch64-linux-android30-clang -O2 -std=gnu11 -Wall -Wextra \
 *       -static -o cpu_account tools/cpu_account.c
 *   adb push cpu_account /data/local/tmp/
 *   adb shell /data/local/tmp/cpu_account 60 > idle.txt     (and linked.txt, with a session running)
 *   adb push idle.txt linked.txt /data/local/tmp/ && adb shell /data/local/tmp/cpu_account diff \
 *       /data/local/tmp/idle.txt /data/local/tmp/linked.txt      (or build it for the PC and diff there)
 */
#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define CORES    16
#define THREADS  8192 /* a power of two */
#define IRQS     512
#define LOOK_S   5
#define GATE     25.0 /* docs: fpvos_view linked at 5 MHz, % of one core */

typedef struct { int tid, pid, cpu, rtprio, policy; unsigned long long start, last_u, last_s, u, s; char name[20], proc[20]; } thread_t;
typedef struct { unsigned long long user, sys, irq, soft, idle; int on; } core_t;
typedef struct { char label[16], name[64]; unsigned long long n[CORES]; } irq_t;

static thread_t g_thread[THREADS];

static int slurp(const char *path, char *buf, size_t size) {
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    size_t have = 0;
    for (ssize_t n; have < size - 1 && (n = read(fd, buf + have, size - 1 - have)) > 0;) have += (size_t)n;
    close(fd);
    buf[have] = 0;
    return (int)have;
}

/* One /proc/.../stat: the name between the brackets (it may hold brackets and blanks), then the numbered fields */
static int stat_read(const char *path, char name[20], thread_t *t) {
    char buf[1024];
    if (slurp(path, buf, sizeof buf) <= 0) return -1;
    char *a = strchr(buf, '('), *b = strrchr(buf, ')');
    if (!a || !b || b <= a) return -1;
    snprintf(name, 20, "%.*s", (int)(b - a - 1), a + 1);
    for (char *p = name; *p; p++) if (isspace((unsigned char)*p)) *p = '_'; /* diff reads the report by words */
    int field = 3;
    for (char *save = NULL, *w = strtok_r(b + 1, " ", &save); w; w = strtok_r(NULL, " ", &save), field++) {
        if (field == 14) t->last_u = strtoull(w, NULL, 10);
        else if (field == 15) t->last_s = strtoull(w, NULL, 10);
        else if (field == 22) t->start = strtoull(w, NULL, 10);
        else if (field == 39) t->cpu = atoi(w);
        else if (field == 40) t->rtprio = atoi(w);
        else if (field == 41) t->policy = atoi(w);
    }
    return field > 41 ? 0 : -1;
}

/* `first`: what was used before we began does not count. Later, a thread not seen before started since: all of it counts. */
static void threads_look(int first) {
    DIR *proc = opendir("/proc");
    if (!proc) return;
    for (struct dirent *p; (p = readdir(proc));) {
        if (!isdigit((unsigned char)p->d_name[0])) continue;
        const int pid = atoi(p->d_name);
        char path[64], pname[20];
        thread_t leader = {0};
        snprintf(path, sizeof path, "/proc/%d/stat", pid);
        if (stat_read(path, pname, &leader)) continue;
        snprintf(path, sizeof path, "/proc/%d/task", pid);
        DIR *task = opendir(path);
        if (!task) continue;
        for (struct dirent *d; (d = readdir(task));) {
            if (!isdigit((unsigned char)d->d_name[0])) continue;
            thread_t now = {.tid = atoi(d->d_name), .pid = pid};
            snprintf(path, sizeof path, "/proc/%d/task/%d/stat", pid, now.tid);
            if (stat_read(path, now.name, &now)) continue;
            memcpy(now.proc, pname, sizeof now.proc);
            unsigned i = (unsigned)now.tid & (THREADS - 1), left = THREADS;
            while (left && g_thread[i].tid && !(g_thread[i].tid == now.tid && g_thread[i].start == now.start)) i = (i + 1) & (THREADS - 1), left--;
            if (!left) continue;
            thread_t *t = &g_thread[i];
            const unsigned long long was_u = t->tid ? t->last_u : first ? now.last_u : 0, was_s = t->tid ? t->last_s : first ? now.last_s : 0;
            now.u = t->u + (now.last_u - was_u);
            now.s = t->s + (now.last_s - was_s);
            *t = now;
        }
        closedir(task);
    }
    closedir(proc);
}

static void cores_read(core_t c[CORES]) {
    static char buf[16384];
    memset(c, 0, CORES * sizeof *c);
    if (slurp("/proc/stat", buf, sizeof buf) <= 0) return;
    for (char *save = NULL, *l = strtok_r(buf, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
        int n;
        unsigned long long v[7];
        if (sscanf(l, "cpu%d %llu %llu %llu %llu %llu %llu %llu", &n, &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6]) != 8 || n < 0 || n >= CORES) continue;
        c[n] = (core_t){v[0] + v[1], v[2], v[5], v[6], v[3] + v[4], 1};
    }
}

static int irqs_read(irq_t *q) {
    static char buf[131072];
    int map[CORES], cols = 0, count = 0;
    if (slurp("/proc/interrupts", buf, sizeof buf) <= 0) return 0;
    char *save = NULL, *l = strtok_r(buf, "\n", &save);
    for (char *p = l; p && (p = strstr(p, "CPU")) && cols < CORES; p += 3) map[cols++] = atoi(p + 3);
    while (count < IRQS && (l = strtok_r(NULL, "\n", &save))) {
        char *colon = strchr(l, ':');
        if (!colon) continue;
        irq_t *e = &q[count++];
        memset(e, 0, sizeof *e);
        while (*l == ' ') l++;
        snprintf(e->label, sizeof e->label, "%.*s", (int)(colon - l), l);
        char *p = colon + 1, *end;
        for (int i = 0; i < cols; i++, p = end) {
            const unsigned long long v = strtoull(p, &end, 10);
            if (end == p) break;
            if (map[i] >= 0 && map[i] < CORES) e->n[map[i]] = v;
        }
        while (*p == ' ') p++;
        /* the last word or two are the driver's name; blanks squeezed */
        size_t n = 0;
        for (; *p && n < sizeof e->name - 1; p++) if (*p != ' ' || (n && e->name[n - 1] != '_')) e->name[n++] = *p == ' ' ? '_' : *p;
    }
    return count;
}

static unsigned long khz(int core) {
    char path[80], buf[32];
    snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq", core);
    return slurp(path, buf, sizeof buf) > 0 ? strtoul(buf, NULL, 10) : 0;
}

static double mono(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

static int by_thread(const void *a, const void *b) {
    const thread_t *x = *(const thread_t *const *)a, *y = *(const thread_t *const *)b;
    const unsigned long long u = x->u + x->s, v = y->u + y->s;
    return u < v ? 1 : u > v ? -1 : 0;
}

static int report(int seconds) {
    static irq_t q0[IRQS], q1[IRQS];
    core_t c0[CORES], c1[CORES];
    double freq[CORES] = {0};
    int looks = 0;
    const int nq0 = irqs_read(q0);
    threads_look(1);
    cores_read(c0);
    const double t0 = mono();
    for (int gone = 0; gone < seconds;) {
        const int step = seconds - gone < LOOK_S ? seconds - gone : LOOK_S;
        sleep((unsigned)step);
        gone += step;
        threads_look(0);
        for (int i = 0; i < CORES; i++) freq[i] += (double)khz(i);
        looks++;
    }
    cores_read(c1);
    const int nq1 = irqs_read(q1);
    const double secs = mono() - t0, pct = 100.0 / ((double)sysconf(_SC_CLK_TCK) * secs);

    printf("seconds %.1f\n\n# core  busy user kernel irq softirq idle  MHz\n", secs);
    double total = 0;
    for (int i = 0; i < CORES; i++) {
        if (!c0[i].on || !c1[i].on) continue;
        const double u = (double)(c1[i].user - c0[i].user) * pct, s = (double)(c1[i].sys - c0[i].sys) * pct;
        const double h = (double)(c1[i].irq - c0[i].irq) * pct, sf = (double)(c1[i].soft - c0[i].soft) * pct;
        total += u + s + h + sf;
        printf("core cpu%d %.1f %.1f %.1f %.1f %.1f %.1f %.0f\n", i, u + s + h + sf, u, s, h, sf,
               (double)(c1[i].idle - c0[i].idle) * pct, looks ? freq[i] / looks / 1000.0 : 0);
    }
    printf("total all %.1f\n", total);

    static const thread_t *order[THREADS];
    int n = 0;
    for (int i = 0; i < THREADS; i++) if (g_thread[i].tid && g_thread[i].u + g_thread[i].s) order[n++] = &g_thread[i];
    qsort(order, (size_t)n, sizeof *order, by_thread);

    /* processes: threads of the same process name added up (diff matches by name, process numbers change) */
    static struct { char name[20]; unsigned long long t; } procs[1024];
    int np = 0;
    for (int i = 0; i < n; i++) {
        int k = 0;
        while (k < np && strcmp(procs[k].name, order[i]->proc)) k++;
        if (k == np && np < 1024) memcpy(procs[np++].name, order[i]->proc, 20);
        if (k < np) procs[k].t += order[i]->u + order[i]->s;
    }
    printf("\n# process  %% of a core\n");
    double view = -1;
    for (int k = 0; k < np; k++) {
        const double v = (double)procs[k].t * pct;
        if (!strcmp(procs[k].name, "fpvos_view")) view = v;
        if (v >= 0.2) printf("proc %s %.1f\n", procs[k].name, v);
    }
    if (view >= 0) printf("# gate: fpvos_view %.1f %%, %s %.0f %%\n", view, view <= GATE ? "within" : "OVER", GATE);
    else printf("# gate: fpvos_view not seen running\n");

    printf("\n# thread  process/thread  %% user+kernel  user kernel  last-core policy rtprio\n");
    for (int i = 0; i < n && i < 30; i++) {
        const thread_t *t = order[i];
        printf("thread %s/%s %.1f %.1f %.1f cpu%d %d %d\n", t->proc, t->name, (double)(t->u + t->s) * pct,
               (double)t->u * pct, (double)t->s * pct, t->cpu, t->policy, t->rtprio);
    }

    printf("\n# interrupt  label:driver  per second, then per core\n");
    static struct { double rate; int i, j; } busy[IRQS];
    int nb = 0;
    for (int i = 0; i < nq1; i++) {
        for (int j = 0; j < nq0; j++) {
            if (strcmp(q1[i].label, q0[j].label)) continue;
            unsigned long long sum = 0;
            for (int c = 0; c < CORES; c++) if (q1[i].n[c] >= q0[j].n[c]) sum += q1[i].n[c] - q0[j].n[c];
            if ((double)sum / secs >= 1.0) busy[nb].rate = (double)sum / secs, busy[nb].i = i, busy[nb].j = j, nb++;
            break;
        }
    }
    for (int k = 0; k < nb && k < 25; k++) {
        for (int m = k + 1; m < nb; m++) if (busy[m].rate > busy[k].rate) {
            const double r = busy[k].rate; const int i = busy[k].i, j = busy[k].j;
            busy[k] = busy[m];
            busy[m].rate = r, busy[m].i = i, busy[m].j = j;
        }
        const irq_t *a = &q0[busy[k].j], *b = &q1[busy[k].i];
        printf("irq %s:%s %.0f", b->label, b->name, busy[k].rate);
        for (int c = 0; c < CORES; c++) if (c1[c].on) printf(" %.0f", b->n[c] >= a->n[c] ? (double)(b->n[c] - a->n[c]) / secs : 0.0);
        printf("\n");
    }
    printf("\n# this tool itself is the process \"cpu_account\" above\n");
    return 0;
}

typedef struct { char key[96]; double a, b; } row_t;

static int by_change(const void *a, const void *b) {
    const row_t *x = a, *y = b;
    const double u = x->b - x->a, v = y->b - y->a;
    return u < v ? 1 : u > v ? -1 : 0;
}

/* Two reports: the first number of every core, total, process, thread and interrupt line, side by side */
static int diff(const char *idle, const char *linked) {
    static row_t row[2048];
    int n = 0;
    for (int side = 0; side < 2; side++) {
        FILE *f = fopen(side ? linked : idle, "r");
        if (!f) return perror(side ? linked : idle), 1;
        for (char line[512]; fgets(line, sizeof line, f);) {
            char kind[8], name[80], key[96];
            double v;
            if (sscanf(line, "%7s %79s %lf", kind, name, &v) != 3 || (strcmp(kind, "core") && strcmp(kind, "total") &&
                strcmp(kind, "proc") && strcmp(kind, "thread") && strcmp(kind, "irq"))) continue;
            snprintf(key, sizeof key, "%s %s", kind, name);
            int i = 0;
            while (i < n && strcmp(row[i].key, key)) i++;
            if (i == n) {
                if (n == 2048) continue;
                memcpy(row[n++].key, key, sizeof key);
            }
            if (side) row[i].b += v; /* threads of one name are added up */
            else row[i].a += v;
        }
        fclose(f);
    }
    qsort(row, (size_t)n, sizeof *row, by_change);
    printf("%-56s %9s %9s %9s\n", "what (% of a core; irq: per second)", "first", "second", "change");
    static const char *const kinds[] = {"total", "core", "proc", "thread", "irq"};
    for (int k = 0; k < 5; k++)
        for (int i = 0; i < n; i++)
            if (!strncmp(row[i].key, kinds[k], strlen(kinds[k])) && (row[i].a >= 0.5 || row[i].b >= 0.5))
                printf("%-56s %9.1f %9.1f %+9.1f\n", row[i].key, row[i].a, row[i].b, row[i].b - row[i].a);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 4 && !strcmp(argv[1], "diff")) return diff(argv[2], argv[3]);
    const int seconds = argc > 1 ? atoi(argv[1]) : 60;
    if (argc > 2 || seconds < 1 || seconds > 3600) return fprintf(stderr, "usage: %s [seconds] | diff first.txt second.txt\n", argv[0]), 2;
    return report(seconds);
}
