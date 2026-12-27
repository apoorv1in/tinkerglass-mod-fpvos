/*
 * guard.c — what the session cannot do for itself:
 *
 *   an armed O4 aircraft   run/fpvos/flying exists while there is one, and the session does not take the radio
 *   a session was killed   run/fpvos/radio without its lock: starts `fpvos_view stock`, which puts DJI's firmware back
 *
 *   DJI's UI               told whether a session runs (stock_osd.c, record.c)
 *
 * After entry.c of the Analog mod and of OpenOFDM.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "fpvos_paths.h"
#include "fpvos_session.h"
#include "osd.h"
#include "tg_fpvos_contract.h"
#include "tg_status.h"

#define ROUND_MS     250
#define RETRY_ROUNDS 120 /* 30 s: a restore takes up to about 25 s */
#define TRIES        3
#define OPEN_ROUNDS  40  /* 10 s for DJI's UI to start telling; then warn that arming is not seen */

static const tg_host *H;
static char g_run[200], g_bin[300];

static int file(char *out, size_t cap, const char *name) {
    const int n = snprintf(out, cap, "%s/%s", g_run, name);
    return n > 0 && (size_t)n < cap ? 0 : -1;
}

static int read_text(const char *path, char *out, size_t cap) {
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    const ssize_t n = read(fd, out, cap - 1);
    close(fd);
    out[n > 0 ? n : 0] = 0;
    return n > 0 ? 0 : -1;
}

/* As the menu starts a program: not our child, in its own session, without our preloads. Only exec-safe calls after
 * the fork: this process has many threads. */
static void run_stock(void) {
    extern char **environ;
    static char *env[256];
    int n = 0;
    for (int i = 0; environ[i] && n < 255; i++)
        if (strncmp(environ[i], "LD_PRELOAD=", 11)) env[n++] = environ[i];
    env[n] = NULL;
    char *argv[] = { g_bin, (char *)"stock", NULL };
    const pid_t pid = fork();
    if (pid == 0) {
        if (fork() != 0) _exit(0);
        setsid();
        const int nul = open("/dev/null", O_RDWR);
        if (nul >= 0) { dup2(nul, 0); dup2(nul, 1); dup2(nul, 2); }
        for (int fd = 3; fd < 1024; fd++) close(fd); /* the UI's devices */
        execve(g_bin, argv, env);
        _exit(127);
    }
    if (pid > 0) waitpid(pid, NULL, 0);
}

static void restore_step(const char *radio, const char *lock) {
    static int wait, tries;
    char mark[64], boot[64];
    if (wait > 0) { wait--; return; }
    if (access(radio, F_OK) != 0) { tries = 0; return; }
    if (fpvos_lock_held(lock)) return;
    if (read_text(radio, mark, sizeof mark) != 0 || read_text("/proc/sys/kernel/random/boot_id", boot, sizeof boot) != 0) return;
    if (strcmp(mark, boot) != 0) { /* the goggles were restarted since, and with them the radio */
        (void)unlink(radio);
        return;
    }
    if (tries >= TRIES) return;
    if (++tries == TRIES) TG_LOG(H, TG_ERROR, "last try to put DJI's radio firmware back; if O4 stays away restart the goggles");
    else TG_LOG(H, TG_WARN, "a session was killed: putting DJI's radio firmware back");
    run_stock();
    wait = RETRY_ROUNDS;
}

static void flying_step(const char *path) {
    static int was;
    const int now = stock_osd_flying();
    if (now == was) return;
    if (now) {
        const int fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
        if (fd < 0) return; /* again in the next round */
        close(fd);
    } else {
        (void)unlink(path);
    }
    was = now;
}

/* DVR Source is the FPV stream: as chosen in fpvos_view's menu (`chosen`, NULL outside a session), else the
 * Recorder setting is at "Camera stream" */
static int stream_mode(const char *chosen) {
    char text[1024];
    if (chosen && read_text(chosen, text, sizeof text) == 0 && (*text == '0' || *text == '1')) return *text == '0';
    if (read_text(TG_PATH_CONFIG "/" TG_FPVOS_SETTINGS_FILE, text, sizeof text) != 0) return 0;
    for (const char *p = text; p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : NULL)
        if (!strncmp(p, TG_FPVOS_RECORDER_KEY "=Camera", sizeof TG_FPVOS_RECORDER_KEY "=Camera" - 1u)) return 1;
    return 0;
}

static void *guard_thread(void *arg) {
    (void)arg;
    char radio[256], lock[256], flying[256], armed[256], status[256], recording[320], request[320], failed[320], asked[320], source[320];
    if (file(radio, sizeof radio, TG_FPVOS_RADIO_FILE) || file(lock, sizeof lock, TG_FPVOS_LOCK_FILE) ||
        file(flying, sizeof flying, TG_FPVOS_FLYING_FILE) || file(armed, sizeof armed, TG_FPVOS_ARMED_FILE) ||
        file(recording, sizeof recording, TG_FPVOS_RECORDING_FILE) ||
        file(request, sizeof request, TG_FPVOS_STREAM_REC_FILE) || file(failed, sizeof failed, TG_FPVOS_REC_FAILED_FILE) ||
        file(asked, sizeof asked, TG_FPVOS_REC_REQUEST_FILE) ||
        file(source, sizeof source, TG_FPVOS_REC_SOURCE_FILE) || file(status, sizeof status, TG_HOME_STATUS)) return NULL;
    (void)unlink(flying);
    if (!fpvos_lock_held(lock)) (void)unlink(status); /* why an earlier session failed */
    int ui = 0, blind = 0, recorded = 0;
    (void)unlink(recording);
    (void)unlink(request);
    (void)unlink(failed);
    (void)unlink(asked);
    (void)unlink(source);
    for (;;) {
        /* The OSD and recorder can be turned off per platform (TG_OSD_UI_ENABLED). The look for an armed
         * aircraft needs no offset, only functions by name, and runs without them, as does the restore below. */
        if (!ui && stock_osd_start(H) == 0) {
            ui = 1;
            if (TG_OSD_UI_ENABLED) record_start(H);
        }
        if (!ui && blind < OPEN_ROUNDS && ++blind == OPEN_ROUNDS)
            TG_LOG(H, TG_WARN, "DJI's UI does not tell: an armed O4 aircraft will not stop a session");
        const int on = fpvos_lock_held(lock);
        stock_osd_session(on);
        if (ui) stock_osd_watch();
        if (ui && TG_OSD_UI_ENABLED) {
            record_step(on, on && access(armed, F_OK) == 0, stream_mode(on ? source : NULL), request);
            if (unlink(asked) == 0 && on) record_toggle(); /* from fpvos_view's menu */
            if (record_failed() && on) { /* for fpvos_view's tone */
                const int fd = open(failed, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
                if (fd >= 0) close(fd);
            }
            const int now_recording = on && record_on(); /* for the HUD: DJI's own mark is not seen */
            if (now_recording != recorded) {
                recorded = now_recording;
                if (!recorded) (void)unlink(recording);
                else {
                    const int fd = open(recording, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
                    if (fd >= 0) close(fd);
                }
            }
        }
        flying_step(flying);
        restore_step(radio, lock);
        usleep(ROUND_MS * 1000);
    }
    return NULL;
}

void guard_start(const tg_host *host) {
    H = host;
    char files[200];
    pthread_t t;
    if (H->path(TG_PATH_KIND_RUN, NULL, g_run, sizeof g_run) <= 0 ||
        H->path(TG_PATH_KIND_FILES, NULL, files, sizeof files) <= 0) return;
    (void)fpvos_view_bin(g_bin, sizeof g_bin, files);
    if (pthread_create(&t, NULL, guard_thread, NULL) == 0) pthread_detach(t);
    else TG_LOG(H, TG_ERROR, "no guard: a killed session would keep the radio until a restart");
}
