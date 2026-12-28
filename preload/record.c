/*
 * record.c — the goggles' recorder during a session (Goggles 3, fw 01.00.1600; Goggles N3, fw 01.00.0900).
 *
 * DJI's media service encodes what the display shows and writes the usual DJI_nnnn.MOV; only the ways to it ask for an
 * aircraft: the shortcut bar's Record and the handler of the buttons. During a session both lead here. The recording ends
 * with the session. From OpenOFDM (record.c), which has the way to the recorder from the Analog mod.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <fcntl.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "fpvos_sym.h"
#include "fpvos_rec_arm.h"
#include "osd.h"

enum { BY_QUICK_BAR = 1, BY_MOTOR_UP = 4, BY_MOTOR_OFF = 5, BY_SESSION_END = 100 };
enum { IDLE = 1, STARTING, RECORDING, STOPPING };       /* media_rec_record_status_e */

static const tg_host *H;
static struct { void *(*get)(void); int (*start)(void *), (*stop)(void *), (*state)(void *); } R;
static volatile int g_ours;     /* started during the session */
/* The camera stream recorder is in fpvos_view and records while the guard keeps its request file (record_step) */
static volatile int g_stream_mode, g_stream; /* the setting; a recording of it is wanted */
static int g_asked;                          /* the guard thread's: the file was made */
static volatile int g_failed;                /* a recording would not start */

static int able(void) { return R.get || g_stream_mode; }

static int state(void) { return R.get ? R.state(R.get()) : IDLE; }
int record_runs(void) { const int s = state(); return g_stream || s == STARTING || s == RECORDING; }

/* With no O4 aircraft DJI's recorder is left at 50 pictures a second, and the panel gives it 60: its files then play a
 * fifth too slow and unevenly. It is set to 60 for a recording of ours and back afterwards. media_rec_param as
 * libMediaRecorderClient sends it: the service takes the fields the mask names (from OpenOFDM, record.c). */
typedef struct { uint32_t mask, id; uint8_t pad0[0x28]; uint32_t fps_num, fps_den; uint8_t pad1[600 - 0x38]; } rec_param_t;
_Static_assert(sizeof(rec_param_t) == 600, "media_rec_param");
#define PARAM_FPS   (1u << 6)
#define RECORDER_ID 1u
#define BACK_ROUNDS 20 /* guard rounds idle before DJI's rate is given back */

static int (*g_param_get)(void *, rec_param_t *), (*g_param_set)(void *, rec_param_t *);
static volatile int g_rate_ours, g_idle_rounds;

static int rate(int (*ask)(void *, rec_param_t *), uint32_t *num, uint32_t *den)
{
    void *handle = clip_recorder_handle();
    if (!handle || !ask) return -1;
    rec_param_t p;
    memset(&p, 0, sizeof p);
    p.mask = PARAM_FPS; p.id = RECORDER_ID; p.fps_num = *num; p.fps_den = *den;
    const int r = ask(handle, &p);
    if (!r) { *num = p.fps_num; *den = p.fps_den; }
    return r;
}

static void rate_set(uint32_t from, uint32_t to, int ours)
{
    uint32_t num = 0, den = 0;
    if (rate(g_param_get, &num, &den) || num != from << 16 || den != 1u << 16) {
        TG_LOG(H, TG_INFO, "recording: rate left as it is (%u/%u)", num, den);
        return;
    }
    num = to << 16;
    const int r = rate(g_param_set, &num, &den);
    if (!r) g_rate_ours = ours;
    TG_LOG(H, r ? TG_WARN : TG_INFO, "recording: rate %u, was %u: %d", to, from, r);
}

static int go(int want, int by)
{
    if (want ? g_stream_mode : g_stream) {
        g_stream = want;
        TG_LOG(H, TG_INFO, "recording: camera stream %s (by %d)", want ? "start" : "stop", by);
        return 0;
    }
    const int s = state();
    if (s == STOPPING) return -1;
    if (want && s == IDLE) { g_idle_rounds = 0; rate_set(50u, 60u, 1); }
    const int r = want ? R.start(R.get()) : R.stop(R.get());
    if (r == 0) g_ours = want;
    else if (want) g_failed = 1;
    TG_LOG(H, r ? TG_WARN : TG_INFO, "recording: %s (by %d, was %d): %d", want ? "start" : "stop", by, s, r);
    return r;
}

static fpvos_rec_arm g_arm; /* the guard thread's; record_press() only takes its claim away */

static int record_press(int trigger, int long_press)
{
    if (!able() || !stock_osd_in_session()) return 0;
    if (!long_press && trigger != BY_MOTOR_UP && trigger != BY_MOTOR_OFF) {
        fpvos_rec_arm_by_hand(&g_arm);
        go(!record_runs(), trigger);
    }
    return 1;
}

/* GlassCoolie::handleRecordCaptureKeyEvent(bool, unsigned char) */
__attribute__((visibility("default")))
void _ZN11GlassCoolie27handleRecordCaptureKeyEventEbh(void *self, _Bool long_press, unsigned char trigger)
{
    static void (*real)(void *, _Bool, unsigned char);
    if (!real) real = (void (*)(void *, _Bool, unsigned char))tg_sym_next("_ZN11GlassCoolie27handleRecordCaptureKeyEventEbh", NULL);
    if (!record_press(trigger, long_press) && real) real(self, long_press, trigger);
}

/* Record in the shortcut bar: grey and dead without an aircraft */
__attribute__((visibility("default"))) int DuQuickBarRecordCaptureItem_configFrameNumber(void *self)
{
    static int (*real)(void *);
    if (!real) *(void **)&real = tg_sym_next("DuQuickBarRecordCaptureItem_configFrameNumber", NULL);
    return (able() && stock_osd_in_session()) || !real ? 0 : real(self);    /* 0: white */
}

__attribute__((visibility("default"))) void DuQuickBarRecordCaptureItem_OnSetActive(void *self, unsigned char active)
{
    static void (*real)(void *, unsigned char);
    if (!real) *(void **)&real = tg_sym_next("DuQuickBarRecordCaptureItem_OnSetActive", NULL);
    if (real) real(self, able() && stock_osd_in_session() ? (unsigned char)record_runs() : active);
}

__attribute__((visibility("default"))) void DuQuickBarRecordCaptureItem_onTap(void *self, void *sender)
{
    static void (*real)(void *, void *);
    if (!real) *(void **)&real = tg_sym_next("DuQuickBarRecordCaptureItem_onTap", NULL);
    if (record_press(BY_QUICK_BAR, 0)) DuQuickBarRecordCaptureItem_OnSetActive(self, 0);
    else if (real) real(self, sender);
}

int record_on(void) { return able() && record_runs(); }

/* "Record" in the HUD's menu: as a press of the button */
void record_toggle(void)
{
    if (!able()) { g_failed = 1; return; }
    fpvos_rec_arm_by_hand(&g_arm);
    go(!record_runs(), BY_QUICK_BAR);
}

int record_failed(void)
{
    const int f = g_failed;
    g_failed = 0;
    return f;
}

/* The file fpvos_view records by. It removes it when it cannot record. */
static int stream_step(int on, const char *request)
{
    int failed = 0;
    if (!on) g_stream = 0;
    if (g_asked && access(request, F_OK) != 0) failed = g_stream, g_failed |= g_stream, g_asked = 0, g_stream = 0;
    else if (g_stream && !g_asked) {
        const int fd = open(request, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
        if (fd >= 0) close(fd), g_asked = 1;
    } else if (!g_stream && g_asked) {
        (void)unlink(request);
        g_asked = 0;
    }
    return failed;
}

void record_step(int on, int armed, int stream_mode, const char *request)
{
    g_stream_mode = stream_mode;
    const int failed = stream_step(on, request);
    if (!able()) return;
    if (state() != IDLE) g_idle_rounds = 0;
    else if (g_rate_ours && (++g_idle_rounds >= BACK_ROUNDS || !on)) { g_rate_ours = 0; rate_set(60u, 50u, 0); }
    if (on) {
        struct timespec t;
        clock_gettime(CLOCK_MONOTONIC, &t);
        const uint32_t ms = (uint32_t)t.tv_sec * 1000u + (uint32_t)(t.tv_nsec / 1000000);
        if (failed) fpvos_rec_arm_failed(&g_arm, ms);
        const int act = fpvos_rec_arm_step(&g_arm, armed, record_runs(), ms);
        if (act == FPVOS_REC_START) go(1, BY_MOTOR_UP);
        else if (act == FPVOS_REC_STOP) go(0, BY_MOTOR_OFF);
        return;
    }
    memset(&g_arm, 0, sizeof g_arm);
    if (!g_ours) return;
    if (!record_runs() || go(0, BY_SESSION_END) == 0) g_ours = 0;     /* else again next round */
}

void record_start(const tg_host *host)
{
    H = host;
    void *get = tg_sym("_ZN13RecordManager11getInstanceEv");
    *(void **)&R.start = tg_sym("_ZN13RecordManager11startRecordEv");
    *(void **)&R.stop = tg_sym("_ZN13RecordManager10stopRecordEv");
    *(void **)&R.state = tg_sym("_ZN13RecordManager11getRecStateEv");
    *(void **)&g_param_get = tg_sym("media_recorder_get_param");
    *(void **)&g_param_set = tg_sym("media_recorder_set_param");
    if (get && R.start && R.stop && R.state) *(void **)&R.get = get;
    else TG_LOG(H, TG_WARN, "no recording during a session: missing symbols");
}
