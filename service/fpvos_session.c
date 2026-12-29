/*
 * fpvos_session.c — the session the menu starts, and who has the radio (fpvos_session.h).
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "fpvos_session.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

#include "fpvos_view_internal.h"
#include "fpvos_channels.h"
#include "fpvos_width.h"
#include "fpvos_rate.h"
#include "tg_contract.h"
#include "tg_fpvos_contract.h"
#include "tg_status.h"
#include "video_dec.h"

#define POLL_MS 100
#define STOP_MS 45000   /* for the child to put DJI's firmware back */

static int64_t mono_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

int fpvos_run_file(char *out, size_t cap, const char *name) {
    const int n = snprintf(out, cap, "%s/fpvos/%s", fpvos_run_root(), name);
    return n > 0 && (size_t)n < cap ? 0 : -1;
}

/* ---- the HUD's screen layer ---- */

/* DJI's arhome service holds gfx1, the layer the HUD draws on: it is stopped for the session and started
 * again after it, as tinkerglass's PC Display does. A supervisor that is killed leaves it stopped until a restart. */
#if defined(__ANDROID__)
static int g_arhome_stopped;

static void arhome_pause(void) {
    char v[PROP_VALUE_MAX] = "";
    const char *off = getenv("FPVOS_HUD");
    if (off && !strcmp(off, "0")) return;
    if (__system_property_get(TG_FPVOS_ARHOME_PROP, v) <= 0 || strcmp(v, "1")) return; /* not ours to start again */
    if (__system_property_get(TG_FPVOS_ARHOME_SVC, v) <= 0 || strcmp(v, "running")) return;
    if (__system_property_set(TG_FPVOS_ARHOME_PROP, "0") != 0) {
        printf("session: cannot stop dji_arhome: no HUD\n");
        return;
    }
    g_arhome_stopped = 1;
    for (int i = 0; i < 50; i++) {
        if (__system_property_get(TG_FPVOS_ARHOME_SVC, v) > 0 && !strcmp(v, "stopped")) return;
        usleep(100000);
    }
    printf("session: dji_arhome did not stop: the HUD may be missing\n");
}

static void arhome_resume(void) {
    if (!g_arhome_stopped) return;
    if (__system_property_set(TG_FPVOS_ARHOME_PROP, "1") != 0) printf("session: cannot start dji_arhome: restart the goggles\n");
    else g_arhome_stopped = 0;
}
#else
static void arhome_pause(void) {}
static void arhome_resume(void) {}
#endif

/* ---- who has the radio ---- */

int fpvos_radio_claim(const char **why) {
    char path[320];
    *why = "cannot create the lock file";
    snprintf(path, sizeof path, "%s/%s", fpvos_run_root(), TG_FPVOS_OPEN_OFDM_LOCK);
    if (fpvos_lock_held(TG_PATH_ANALOG_DIR "/" TG_FPVOS_ANALOG_LOCK)) { *why = "Analog has the radio"; return -1; }
    if (fpvos_lock_held(path)) { *why = "OpenOFDM has the radio"; return -1; }
    snprintf(path, sizeof path, "%s/%s", fpvos_run_root(), TG_FPVOS_RAVEN_LOCK);
    if (fpvos_lock_held(path) || fpvos_lock_held(TG_FPVOS_RAVEN_STANDALONE_LOCK)) { *why = "Raven has the radio"; return -1; }
    if (fpvos_run_file(path, sizeof path, TG_FPVOS_FLYING_FILE) != 0) return -1;
    if (access(path, F_OK) == 0) { *why = "An O4 aircraft is armed"; return -1; }

    if (fpvos_run_file(path, sizeof path, "") != 0) return -1;
    (void)mkdir(path, 0771);
    if (fpvos_run_file(path, sizeof path, TG_FPVOS_LOCK_FILE) != 0) return -1;
    const int fd = open(path, O_RDWR | O_CREAT, 0644); /* no O_CLOEXEC: the child holds it too */
    if (fd < 0) return -1;
    for (int i = 0; i < 20; i++) { /* who only looks holds it for a moment */
        if (flock(fd, LOCK_EX | LOCK_NB) == 0) return 0; /* fd stays open until the process ends */
        usleep(10000);
    }
    close(fd);
    *why = "fpvOS already runs";
    return -1;
}

int fpvos_radio_claimed(void) {
    char path[320];
    return fpvos_run_file(path, sizeof path, TG_FPVOS_LOCK_FILE) == 0 && fpvos_lock_held(path);
}

static int boot_id(char *out, size_t cap) {
    const int fd = open("/proc/sys/kernel/random/boot_id", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    const ssize_t n = read(fd, out, cap - 1);
    close(fd);
    if (n <= 0) return -1;
    out[n] = 0;
    return 0;
}

int fpvos_radio_load(const s2_load_plan *plan, const volatile int *stop) {
    char path[320], id[64];
    if (fpvos_run_file(path, sizeof path, TG_FPVOS_RADIO_FILE) != 0 || boot_id(id, sizeof id) != 0 ||
        tg_status_store(path, id) != 0) {
        fprintf(stderr, "fpvos_view: cannot note that the radio is taken: %s\n", strerror(errno));
        return -1;
    }
    return s2_radio_load_volatile(plan, stop);
}

int fpvos_radio_stock(void) {
    char path[320];
    if (s2_radio_stock(1) != 0) return -1;
    if (fpvos_run_file(path, sizeof path, TG_FPVOS_RADIO_FILE) == 0) (void)unlink(path);
    return 0;
}

static int radio_taken(void) {
    char path[320];
    return fpvos_run_file(path, sizeof path, TG_FPVOS_RADIO_FILE) == 0 && access(path, F_OK) == 0;
}

/* ---- status and log ---- */

static int g_status_on;

static void status_write(int with_pid, const char *tone, const char *value, const char *detail, const char *shortv, int level) {
    static char last[512];
    char path[320], text[512];
    if (!g_status_on || fpvos_run_file(path, sizeof path, TG_HOME_STATUS) != 0) return;
    int n = with_pid ? tg_status_self(text, sizeof text) : 0;
    if (n < 0 || (size_t)n >= sizeof text) return;
    n += snprintf(text + n, sizeof text - (size_t)n, "tone=%s\nvalue=%s\ndetail=%s\nshort=%s\npill=picture %s -\n",
                  tone, value, detail, shortv, tone);
    if ((size_t)n >= sizeof text) return;
    if (level >= 0) n += snprintf(text + n, sizeof text - (size_t)n, "glyph=signal\nlevel=%d\n", level);
    if ((size_t)n >= sizeof text || !strcmp(text, last)) return;
    if (tg_status_store(path, text) == 0) memcpy(last, text, sizeof last);
}

void fpvos_session_status_on(void) { g_status_on = 1; }

void fpvos_session_status(const char *tone, const char *value, const char *detail, const char *shortv, int level) {
    status_write(1, tone, value, detail, shortv, level);
}

/* fpvos.log to fpvos.log.1 */
static void log_copy(void) {
    char path[320], old[324], buf[4096];
    if (fpvos_run_file(path, sizeof path, TG_FPVOS_LOG_FILE) != 0) return;
    snprintf(old, sizeof old, "%s.1", path);
    const int in = open(path, O_RDONLY | O_CLOEXEC);
    const int out = in < 0 ? -1 : open(old, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    ssize_t n;
    while (out >= 0 && (n = read(in, buf, sizeof buf)) > 0)
        if (write(out, buf, (size_t)n) != n) break;
    if (out >= 0) close(out);
    if (in >= 0) close(in);
}

void fpvos_session_log_cap(void) {
    struct stat st;
    if (g_status_on && fstat(STDOUT_FILENO, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > TG_FPVOS_LOG_MAX_BYTES)
    {
        log_copy(); /* a copy, not a rename: the other processes of the session keep this file open */
        (void)ftruncate(STDOUT_FILENO, 0);
    }
}

static void log_open(void) {
    char path[320];
    if (fpvos_run_file(path, sizeof path, TG_FPVOS_LOG_FILE) != 0) return;
    /* The last session's log is kept, with its own older part: a fault is often looked at after a restart. With the
     * two of this session that is four files of TG_FPVOS_LOG_MAX_BYTES at most. */
    char old[336], prev[336];
    snprintf(prev, sizeof prev, "%s.prev", path);
    (void)rename(path, prev);
    snprintf(old, sizeof old, "%s.1", path);
    snprintf(prev, sizeof prev, "%s.prev.1", path);
    if (rename(old, prev) != 0) (void)unlink(prev);
    const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) return;
    (void)dup2(fd, STDOUT_FILENO);
    (void)dup2(fd, STDERR_FILENO);
    close(fd);
    setvbuf(stdout, NULL, _IOLBF, 0);
}

/* ---- settings (mod.json "config") ---- */

/* What the file says for `key`, "" if nothing */
static const char *setting(const char *key, char *line, size_t cap) {
    const char *path = getenv("FPVOS_SETTINGS"); /* tests */
    const size_t n = strlen(key);
    int found = 0;
    FILE *f = fopen(path && *path ? path : TG_PATH_CONFIG "/" TG_FPVOS_SETTINGS_FILE, "re");
    while (f && !found && fgets(line, (int)cap, f)) found = !strncmp(line, key, n) && line[n] == '=';
    if (f) fclose(f);
    return found ? line + n + 1u : "";
}

static char g_hud[360];

void fpvos_setting_hud(const char *data_dir) { snprintf(g_hud, sizeof g_hud, "%s/hud.conf", data_dir); }

/* A number the HUD's menu kept, 0: none */
static long hud_value(const char *key) {
    char line[64];
    const size_t n = strlen(key);
    long v = 0;
    FILE *f = *g_hud ? fopen(g_hud, "re") : NULL;
    while (f && fgets(line, sizeof line, f))
        if (!strncmp(line, key, n) && line[n] == '=') v = strtol(line + n + 1u, NULL, 10);
    if (f) fclose(f);
    return v;
}

int fpvos_setting_width(void) {
    char line[128];
    const long hud = hud_value("width");
    if (hud == 5 || hud == 10 || hud == 20 || hud == 40) return (int)hud;
    const int mhz = fpvos_width_parse(setting(TG_FPVOS_WIDTH_KEY, line, sizeof line));
    return mhz ? mhz : TG_FPVOS_WIDTH_DEFAULT_MHZ;
}

int fpvos_setting_source(void) {
    char line[128];
    return strncmp(setting(TG_FPVOS_RECORDER_KEY, line, sizeof line), "Camera", 6u) != 0;
}

int fpvos_setting_max_mcs(void) {
    const long v = hud_value("max_mcs");
    return v == 3 || v == 5 || v == 6 || v == 8 ? (int)v : 0;
}

int fpvos_setting_profile(void) {
    const long v = hud_value("link_profile");
    return v == FPVOS_PROFILE_LOW || v == FPVOS_PROFILE_QUALITY ? (int)v : FPVOS_PROFILE_BALANCED;
}

fpvos_air_want fpvos_setting_air(void) {
    char line[128];
    const int mw = atoi(setting(TG_FPVOS_AIR_POWER_KEY, line, sizeof line)); /* "Keep": 0 */
    fpvos_air_want w = { .power = mw == 25 || mw == 100 || mw == 200 ? mw : 0 };
    const char *low = setting(TG_FPVOS_LOW_POWER_KEY, line, sizeof line); /* "1", "0": from when it was a switch */
    w.low_power = !strncmp(low, "On", 2) || *low == '1' ? 1 : !strncmp(low, "Off", 3) || *low == '0' ? 0 : -1;
    return w;
}

ar8030_picture_mode fpvos_setting_video(void) {
    char line[128];
    const char *v = setting(TG_FPVOS_VIDEO_KEY, line, sizeof line);
    unsigned height = 0u, fps = 0u;
    ar8030_picture_mode m;
    memset(&m, 0, sizeof m);
    const long hud = hud_value("mode"); /* width << 19 | height << 8 | fps, see fpvos_menu.c */
    if (hud > 0) {
        m.width = (uint32_t)hud >> 19;
        m.height = (uint32_t)hud >> 8 & 0x7ffu;
        m.fps = (uint32_t)hud & 0xffu;
        return m;
    }
    if (sscanf(v, "%up%u", &height, &fps) == 2 && (height == 720u || height == 1080u) && fps >= 50u && fps <= 100u) {
        m.width = height == 720u ? 1280u : 1920u;
        m.height = height;
        m.fps = fps;
    }
    return m;
}

/* ---- the supervisor ---- */

/* The channel list, or another aircraft chosen in Select Aircraft, wants the session to end. */
static int left(void) {
    char p[320];
    return fpvos_run_file(p, sizeof p, TG_FPVOS_LEAVE_FILE) == 0 && unlink(p) == 0;
}

/* then: the channel to move to once paired, -1: stay */
static pid_t child_start(const char *assets, int channel, int pair, int then, const ar8030_picture_mode *mode) {
    char a[360], c[24], w[24], v[40];
    snprintf(a, sizeof a, "--assets=%s", assets);
    snprintf(c, sizeof c, "--channel=%d", channel);
    snprintf(w, sizeof w, "--width=auto:%d", fpvos_setting_width());
    char *argv[14] = { (char *)"fpvos_view", (char *)"join", (char *)"--session", a, c };
    int n = 5;
    /* No transmit while the contract has it off. join's own defaults set the gain and the front end for the board. */
    if (TG_S2DSP_TX_LIVE) argv[n++] = (char *)"--live-tx";
    argv[n++] = w;
    argv[n++] = (char *)"--quad"; /* all four antennas, at every width */
    char t[24];
    if (pair && then >= 0) {
        snprintf(t, sizeof t, "--then=%d", then);
        argv[n++] = t;
    }
    if (pair) argv[n++] = (char *)"--bind";
    if (mode->width && TG_S2DSP_TX_LIVE) { /* asking takes transmit */
        snprintf(v, sizeof v, "--video=%ux%u@%u", (unsigned)mode->width, (unsigned)mode->height, (unsigned)mode->fps);
        argv[n++] = v;
#if TG_S2DSP_BOARD_N3
        argv[n++] = (char *)"--free-panel"; /* locking the panel to the camera is unchecked there */
#endif
    }
    argv[n] = NULL;
    fflush(stdout);
    const pid_t parent = getpid(), pid = fork();
    if (pid == 0) {
#ifdef __linux__
        (void)prctl(PR_SET_PDEATHSIG, SIGTERM); /* it must not go on without us */
#endif
        if (getppid() != parent) _exit(FPVOS_END_STOPPED);
        execv("/proc/self/exe", argv);
        _exit(127);
    }
    (void)setenv("FPVOS_RESTARTED", "1", 1); /* the next receiver of this session plays no start-up tune */
    return pid;
}

/* Its exit code, or minus the signal. Ends it on SIGTERM to us, or when left() says so. */
static int child_wait(pid_t pid) {
    int64_t asked = 0;
    int killed = 0;
    for (;;) {
        int st;
        const pid_t w = waitpid(pid, &st, WNOHANG);
        if (w == pid) return WIFEXITED(st) ? WEXITSTATUS(st) : -WTERMSIG(st);
        if (w < 0 && errno != EINTR) return -1;
        usleep(POLL_MS * 1000u);
        if (left()) {
            printf("session: another aircraft or channel was chosen\n");
            g_stop = 1;
        }
        if (g_stop && !asked) {
            asked = mono_ms();
            fpvos_session_status("amber", "Stopping", "Back to O4", "Stopping", -1);
            kill(pid, SIGTERM);
        } else if (asked && !killed && mono_ms() - asked > STOP_MS) {
            printf("session: the receiver hangs: killed\n");
            killed = 1;
            kill(pid, SIGKILL);
        }
    }
}

/* The receiver's own programs, the decoder's and the panel's guard, come to us when it is gone. No receiver is started before
 * they have ended: two decoders at a time can take the goggles down. 0, or -1 if one does not end. */
#define GONE_MS 10000
static int leftovers_wait(void) {
    const int64_t t0 = mono_ms();
    for (;;) {
        const pid_t w = waitpid(-1, NULL, WNOHANG);
        if (w < 0 && errno == ECHILD) return 0;
        if (w > 0) continue;
        if (mono_ms() - t0 > GONE_MS) return -1;
        usleep(5000);
    }
}

static const char *end_text(int code) {
    switch (code) {
    case FPVOS_END_RADIO:       return "The radio did not start";
    case FPVOS_END_STREAM:      return "The radio stopped";
    case FPVOS_END_NO_AIR_UNIT: return "No air unit heard";
    case FPVOS_END_PAIRING:     return "The air unit is in pairing mode";
    case FPVOS_END_LOST:        return "Air unit lost";
    case FPVOS_END_SCREEN:      return "The screen is in use";
    case FPVOS_END_SETTING:     return "Settings changed";
    case FPVOS_END_NO_MODE:     return "No such resolution";
    case FPVOS_END_DECODER:     return "The video decoder did not start";
    default:                    return "The receiver crashed";
    }
}

int cmd_session(int argc, char **argv) {
    int pair = argc > 2 && !strcmp(argv[2], "--pair");
    const char *why = NULL, *assets = getenv("TG_DATA_DIR");
    if (!assets || !*assets) assets = TG_PATH_DATA "/fpvos";
    if (fpvos_radio_claim(&why) != 0) {
        fprintf(stderr, "session: not started: %s\n", why);
        if (strcmp(why, "fpvOS already runs") != 0) { /* else the status is the other one's */
            fpvos_session_status_on();
            status_write(0, "red", "Not started", why, "Refused", -1);
        }
        return 1;
    }
    log_open();
    fpvos_session_status_on();
#ifdef __linux__
    (void)prctl(PR_SET_CHILD_SUBREAPER, 1); /* see leftovers_wait() */
#endif

    (void)left(); /* meant for an earlier one */
    fpvos_setting_hud(assets);
    int ch = fpvos_ch_load(assets);
    const int then = ch; /* the goggles' channel when pairing was asked for */
    ar8030_picture_mode missing;    /* the resolution the air unit does not have */
    memset(&missing, 0, sizeof missing);
    char name[48];
    snprintf(name, sizeof name, "%sCH %d", pair ? "Pairing on " : "", fpvos_ch_number(pair ? TG_FPVOS_PAIRING_CHANNEL : ch));

    fpvos_session_policy policy = { 0 };
    const char *detail = name;
    arhome_pause();
    int code = FPVOS_END_STOPPED, again = 1;
    while (again && !g_stop) {
        fpvos_session_status("amber", "Starting", detail, "Starting", -1);
        const int64_t t0 = mono_ms();
        ar8030_picture_mode mode = fpvos_setting_video();
        if (!memcmp(&mode, &missing, sizeof mode)) memset(&mode, 0, sizeof mode);
        const pid_t pid = child_start(assets, pair ? TG_FPVOS_PAIRING_CHANNEL : ch, pair,
                                      then != TG_FPVOS_PAIRING_CHANNEL && fpvos_ch_row(then) >= 0 ? then : -1, &mode); /* they pair on one only */
        if (pid < 0) {
            printf("session: fork: %s\n", strerror(errno));
            code = -1;
            break;
        }
        code = child_wait(pid);
        if (leftovers_wait() != 0) {
            printf("session: a program of the receiver does not end: no other is started\n");
            code = FPVOS_END_DECODER;
            break;
        }
        if (g_stop) break;
        /* its decoder kept failing as a program of its own: from now on within the receiver, as before there was one */
        if (code == FPVOS_END_DECODER) (void)setenv(VIDEO_DEC_ENV, "here", 1);
        again = fpvos_session_again(&policy, code, mono_ms() - t0);
        detail = end_text(code);
        ch = fpvos_ch_load(assets); /* the receiver keeps another when the link moved, or the air unit was found there */
        /* the receiver has the pairing window: only one that never got going is told to pair again */
        if ((code != FPVOS_END_RADIO && code != FPVOS_END_STREAM) || mono_ms() - t0 >= 30000) pair = 0;
        if (code == FPVOS_END_NO_MODE) missing = mode;
        snprintf(name, sizeof name, "%sCH %d", pair ? "Pairing on " : "", fpvos_ch_number(pair ? TG_FPVOS_PAIRING_CHANNEL : ch));
        printf("session: the receiver ended with %d: %s%s\n", code, code ? detail : "stopped", again ? ", again" : "");
        fpvos_session_log_cap();
    }

    arhome_resume();

    /* A child that crashed or was killed left our firmware on the radio */
    int stuck = radio_taken() && fpvos_radio_stock() != 0;
    if (stuck) {
        printf("session: DJI's radio firmware did not come back: restart the goggles\n");
        status_write(0, "red", "Radio not restored", "Restart the goggles", "Failed", -1);
    } else if (!g_stop && code != FPVOS_END_STOPPED) {
        status_write(0, "red", "Failed", end_text(code), "Failed", -1);
    } else {
        char path[320];
        if (fpvos_run_file(path, sizeof path, TG_HOME_STATUS) == 0) (void)unlink(path);
    }
    printf("session: ended\n");
    return stuck || (!g_stop && code) ? 1 : 0;
}
