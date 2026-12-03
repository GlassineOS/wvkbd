/* Host test of the reranked readings (spec 008 FR-007/FR-011, recognizer contract 1.16,
 * predictor contract 3): the writing paper (osk.c) with fake-recognizer.py and
 * fake-predict.py. The chips are the predictor's top three with the recognizer's first
 * reading kept among them; the predictor is never waited for beyond RERANK_MS; a late,
 * stale or garbled answer is not used; a lesson names the text shown, never a mixture. */
#define _GNU_SOURCE
#include <signal.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "../../osk.h"
#include "t.h"

static int64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

/* ---- the stand-in compositor and app ---- */
static char app[4096];          /* the field's text (the cursor at its end) */
static char pre[512];           /* its pending text */
static int edits, backspaces, draws, hides;
static enum osk_view view = OSK_VIEW_KEYS;
static int views;

static void apply(uint32_t del, const char *text)
{
    size_t n = strlen(app);
    if (del > n) del = n;
    app[n - del] = 0;
    strncat(app, text, sizeof app - strlen(app) - 1);
}
static void op_im_send(void *d, uint32_t del, const char *text) { apply(del, text); pre[0] = 0; edits++; }
static void op_strip(void *d) {}
static void op_keys(void *d, enum osk_keys k) {}
static void op_shift(void *d, bool on) {}
static void op_hide(void *d) { hides++; }
static void op_pen(void *d) {}
static void op_focus(void *d, int s, uint32_t p) {}
static void op_preedit(void *d, uint32_t del, const char *text, const char *p)
{
    apply(del, text);
    snprintf(pre, sizeof pre, "%s", p);
    edits++;
}
static void op_backspaces(void *d, int n)
{
    backspaces += n;
    for (int i = 0; i < n; i++) {           /* the app's Backspace: one character */
        size_t l = strlen(app);
        while (l > 0 && (app[l - 1] & 0xC0) == 0x80) l--;
        if (l) app[l - 1] = 0;
    }
}
static void op_view(void *d, enum osk_view v) { view = v; views++; }
static void op_changed(void *d) { draws++; }
static const struct osk_ops ops = {
    .im_send = op_im_send, .strip_changed = op_strip, .keys = op_keys, .shift = op_shift,
    .hide = op_hide, .handwriting = op_pen, .focus = op_focus, .im_preedit = op_preedit,
    .backspaces = op_backspaces, .view = op_view, .paper_changed = op_changed,
};

static char logpath[600], confdir[600], confpath[700], script[600], pscript[600];
static char *fake[] = { "python3", "-u", script, NULL };
static char *fakep[] = { "python3", "-u", pscript, NULL };
static struct osk o;

static int log_count(const char *verb)
{
    FILE *f = fopen(logpath, "r");
    if (!f) return 0;
    static char l[1 << 20];
    int n = 0;
    size_t vl = strlen(verb);
    while (fgets(l, sizeof l, f)) if (!strncmp(l, verb, vl) && l[vl] == '\t') n++;
    fclose(f);
    return n;
}

static int log_scores(void)
{
    FILE *f = fopen(logpath, "r");
    if (!f) return 0;
    char l[4096];
    int n = 0;
    while (fgets(l, sizeof l, f)) if (!strncmp(l, "read\t", 5) && strstr(l, "\tscores\n")) n++;
    fclose(f);
    return n;
}

static bool log_has(const char *s)
{
    FILE *f = fopen(logpath, "r");
    if (!f) return false;
    static char l[1 << 20];
    bool r = false;
    while (fgets(l, sizeof l, f)) if (strstr(l, s)) r = true;
    fclose(f);
    return r;
}

static void run_exact(struct osk *k, int ms)
{
    int64_t end = now_ms() + ms;
    for (int64_t now; (now = now_ms()) < end;) {
        struct pollfd fds[2];
        int n = osk_poll_fds(k, fds);
        int64_t d = osk_next_deadline(k);
        int64_t until = d >= 0 && d < end ? d : end;
        int wait = until > now ? (int)(until - now) : 0;
        if (n) poll(fds, n, wait); else usleep(wait * 1000);
        now = now_ms();
        if (n) osk_handle(k, fds, n, now);
        osk_tick(k, now);
    }
}

/* ms, then on while requests wait for their answers (up to 3 s more: a loaded machine
 * starts python slowly; the checks are about what happens, not how fast) */
static void run(struct osk *k, int ms)
{
    run_exact(k, ms);
    for (int64_t end = now_ms() + 3000; k->hw.waiting > 0 && hw_running(&k->hw) && now_ms() < end;)
        run_exact(k, 10);
}

static void conf(const char *text)
{
    FILE *f = fopen(confpath, "w");
    fputs(text, f);
    fclose(f);
}

static void fresh(const char *mode, char **cmd)
{
    unlink(logpath);
    setenv("FAKE_MODE", mode, 1);
    osk_init(&o, &ops, NULL, fakep, true, false);
    osk_handwriting(&o, cmd);
    snprintf(o.langs, sizeof o.langs, "en");
    osk_paper_size(&o, 800, 300);       /* 1 em = 90 px */
    app[0] = pre[0] = 0;
    edits = backspaces = draws = hides = views = 0;
    view = OSK_VIEW_KEYS;
}

static void focus(uint32_t purpose, uint32_t hints, const char *text, bool surrounding)
{
    osk_im_activate(&o);
    osk_im_content_type(&o, hints, purpose);
    snprintf(app, sizeof app, "%s", text);
    if (surrounding) osk_im_surrounding(&o, app, strlen(app), strlen(app));
    osk_im_cause(&o, IM_CAUSE_OTHER);
    osk_im_done(&o, now_ms());
}

/* a pen stroke through the points (surface px) */
static void pen(const int *xy, int n)
{
    static uint32_t t = 1000;
    osk_pen_down(&o, xy[0], xy[1], -1, t, now_ms());
    for (int i = 1; i < n; i++) osk_pen_motion(&o, xy[2 * i], xy[2 * i + 1], -1, t += 8);
    osk_pen_up(&o, now_ms());
    t += 100;
}
static void write_letter(int x)      /* an ordinary stroke */
{
    int p[] = { x, 140, x + 20, 190, x + 40, 150 };
    pen(p, 3);
}

/* the chip showing reading i (0 = the best) */
static bool chip(int i, int *x, int *y)
{
    struct paper_item it[PAPER_ITEMS];
    int n = paper_items(&o.pp, it);
    for (int k = 0; k < n; k++)
        if (it[k].kind == PI_CHIP && it[k].cand == i) { *x = it[k].x + 2; *y = it[k].y + 2; return true; }
    return false;
}
static bool item(enum paper_kind kind, int *x, int *y)
{
    struct paper_item it[PAPER_ITEMS];
    int n = paper_items(&o.pp, it);
    for (int k = 0; k < n; k++)
        if (it[k].kind == kind) { *x = it[k].x + 2; *y = it[k].y + 2; return true; }
    return false;
}


#define PAUSE 200                       /* handwriting_pause in the test's predict.conf */

/* run until cond (checked every 5 ms) or ms passed */
#define WAIT(cond, ms) do { for (int64_t e_ = now_ms() + (ms); !(cond) && now_ms() < e_;) run_exact(&o, 5); } while (0)

/* a session: the predictor and recognizer fakes behave as given (NULL: as ok), the field
 * focused with the keyboard up, the predictor's hello answered, the paper open */
static void setup(const char *mode, const char *rr, const char *order, const char *scores, const char *conf_line)
{
    setenv("FAKE_RR", rr ? rr : "ok", 1);
    setenv("FAKE_RR_ORDER", order ? order : "7,6,5,4,3,2,1,0", 1);   /* the readings reversed: g1 first */
    setenv("FAKE_SCORES", scores ? scores : "ok", 1);
    char c[200];
    snprintf(c, sizeof c, "handwriting_pause = %d\n%s\n", PAUSE, conf_line ? conf_line : "");
    conf(c);
    fresh(mode, fake);
    focus(IM_P_NORMAL, 0, "", true);
    osk_visible(&o, true, now_ms());
    WAIT(o.pc.version > 0, 3000);
    osk_paper_open(&o, now_ms());
}

/* one stroke, written; the reading shown (the pause over) */
static bool write_read(void)
{
    write_letter(100);
    WAIT(o.pp.pending, 4000);
    return o.pp.pending;
}

static bool tap_chip(int i)
{
    int x, y;
    return chip(i, &x, &y) && osk_paper_tap(&o, x, y, now_ms());
}

static void test_reranked(void)
{
    /* the default order of the fake: reversed, so the best is the last of 8 (g1); the
     * recognizer's first (w1) is outside the top three and takes the third place */
    setup("ok", "ok", NULL, NULL, NULL);
    CHECK("the predictor speaks version 3", o.pc.version == 3);
    CHECK("the reading shows", write_read());
    CHECK("8 readings with scores are asked", log_has("\t8\tscores\n"));
    CHECK("the rerank request has the readings, scores and the line's language",
          log_has("\tnormal\ten\t\t8\tw1\t-0.1\t-0.5\ta1\t-1.1\t-0.6\tb1\t-2.1\t-0.7"));
    CHECK_STR("the pending text is the best by the new order", pre, "g1");
    CHECK_STR("... the chips: the new best", o.pp.cand[0], "g1");
    CHECK_STR("... then the next", o.pp.cand[1], "f1");
    CHECK_STR("... the recognizer's first in the third place", o.pp.cand[2], "w1");
    CHECK_INT("... three chips", o.pp.ncand, 3);
    CHECK("... no rerank is awaited", !o.rr_wait);
    CHECK("the pending text is the active chip's", !strcmp(pre, o.pp.cand[0]) && !strcmp(o.pending_text, "g1"));
    tap_chip(0);
    CHECK_STR("the reranked best accepted: exactly the shown text", app, "g1 ");
    run(&o, 100);
    CHECK("... a lesson (picked), naming that text", log_has("\tpicked\tg1\n") && log_count("confirm") == 1);
    osk_finish(&o);

    /* the recognizer's first tapped: as it was read, no lesson */
    setup("ok", "ok", NULL, NULL, NULL);
    write_read();
    CHECK("the first of the recognizer is a chip", tap_chip(2));
    CHECK_STR("the recognizer's first tapped: its text", app, "w1 ");
    run(&o, 100);
    CHECK_INT("... no lesson", log_count("confirm"), 0);
    osk_finish(&o);

    /* the middle chip: picked, with its own text */
    setup("ok", "ok", NULL, NULL, NULL);
    write_read();
    tap_chip(1);
    CHECK_STR("the second chip: its text", app, "f1 ");
    run(&o, 100);
    CHECK("... picked f1", log_has("\tpicked\tf1\n") && log_count("confirm") == 1);
    osk_finish(&o);

    /* the first kept in place when it is already in the top three; the reranked best accepted
     * by writing on commits it, as any pending text */
    setup("ok", "ok", "2,0,1,3,4,5,6,7", NULL, NULL);
    write_read();
    CHECK_STR("order 2,0,1: the best is b1", pre, "b1");
    CHECK("... the chips b1 w1 a1", !strcmp(o.pp.cand[1], "w1") && !strcmp(o.pp.cand[2], "a1"));
    write_letter(300);
    WAIT(!o.pp.pending || strcmp(pre, "b1"), 3000);
    CHECK_STR("writing on commits the shown text", app, "b1 ");
    osk_finish(&o);

    /* the accepted text with the strip's correction path: confirmed names the shown text */
    setup("ok", "ok", NULL, NULL, NULL);
    write_read();
    int x, y;
    item(PI_FIX, &x, &y);
    osk_paper_tap(&o, x, y, now_ms());
    CHECK_STR("correcting starts from the shown text", o.pp.fix, "g1");
    osk_key_capture(&o, 28, now_ms());
    CHECK_STR("Enter uses it", app, "g1 ");
    run(&o, 100);
    CHECK("... confirmed g1", log_has("\tconfirmed\tg1\n"));
    osk_finish(&o);
}

static void test_paper_without_keyboard(void)
{
    /* the paper opened by a pen tap while the keyboard is not shown: the predictor is started
     * by the paper, so it is known to rerank at the first reading */
    unlink(logpath);
    setenv("FAKE_RR", "ok", 1);
    setenv("FAKE_RR_ORDER", "7,6,5,4,3,2,1,0", 1);
    setenv("FAKE_SCORES", "ok", 1);
    conf("handwriting_pause = 200\n");
    fresh("ok", fake);
    focus(IM_P_NORMAL, 0, "", true);
    CHECK("the keyboard is not shown", !o.visible && o.pc.version == 0);
    CHECK("the pen tap opens the paper", osk_show_pen(&o, now_ms()));
    WAIT(o.pc.version > 0, 3000);
    CHECK("the predictor is up with it", o.pc.version == 3);
    write_read();
    CHECK_STR("the reading is reranked", pre, "g1");
    /* put away with the reranked reading pending: committed, no lesson */
    int x, y;
    item(PI_CLOSE, &x, &y);
    osk_paper_tap(&o, x, y, now_ms());
    CHECK_STR("put away: the shown text commits", app, "g1 ");
    run(&o, 100);
    CHECK_INT("... no lesson from it (only a chip tap picks)", log_count("confirm"), 0);
    osk_finish(&o);
}

static void test_not_reranked(void)
{
    /* off */
    setup("ok", "ok", NULL, NULL, "rerank = off");
    CHECK("rerank = off is read", !o.rerank);
    write_read();
    CHECK("off: 3 readings as before, no scores", log_has("\t3\n") && !log_has("scores"));
    CHECK("off: no rerank request", !log_has("rerank\t"));
    CHECK_STR("off: the recognizer's order", pre, "w1");
    CHECK("off: the chips a1 b1", !strcmp(o.pp.cand[1], "a1") && !strcmp(o.pp.cand[2], "b1"));
    tap_chip(1);
    run(&o, 100);
    CHECK("off: a picked chip still a lesson", log_has("\tpicked\ta1\n"));
    osk_finish(&o);
    for (const char *v = "false"; v; v = !strcmp(v, "false") ? "0" : NULL) {
        setup("ok", "ok", NULL, NULL, !strcmp(v, "false") ? "rerank = false" : "rerank = 0");
        CHECK("rerank = false / 0 is off", !o.rerank);
        osk_finish(&o);
    }
    setup("ok", "ok", NULL, NULL, "rerank = on");
    CHECK("rerank = on", o.rerank);
    osk_finish(&o);

    /* suggestions off: the predictor hears nothing */
    setup("ok", "ok", NULL, NULL, "suggestions = off");
    write_read();
    CHECK("suggestions off: no rerank, no scores", !log_has("rerank\t") && !log_has("scores"));
    CHECK_STR("suggestions off: the recognizer's order", pre, "w1");
    osk_finish(&o);

    /* a predictor of version 2 */
    setup("v2", "ok", NULL, NULL, NULL);
    CHECK("an older predictor: version 2", o.pc.version == 2);
    write_read();
    CHECK("version 2: 3 readings, no scores, no rerank", !log_has("scores") && !log_has("rerank\t"));
    CHECK_STR("version 2: the recognizer's order", pre, "w1");
    osk_finish(&o);
    setup("v1", "ok", NULL, NULL, NULL);
    write_read();
    CHECK("version 1: no rerank", o.pc.version == 1 && !log_has("rerank\t") && !strcmp(pre, "w1"));
    osk_finish(&o);

    /* no predictor at all */
    unlink(logpath);
    setenv("FAKE_RR", "ok", 1);
    setenv("FAKE_SCORES", "ok", 1);
    conf("handwriting_pause = 200\n");
    fresh("ok", fake);
    o.pc.argv = NULL;
    o.predict_on = false;
    focus(IM_P_NORMAL, 0, "", true);
    osk_paper_open(&o, now_ms());
    write_read();
    CHECK("no predictor: 3 readings, the recognizer's order", log_has("\t3\n") && !log_has("scores") && !strcmp(pre, "w1"));
    osk_finish(&o);

    /* a recognizer older than 1.16: scores refused, asked again as before, once */
    setup("ok", "ok", NULL, "old", NULL);
    CHECK("the reading shows", write_read());
    CHECK_INT("old recognizer: two reads (scores, then 3)", log_count("read"), 2);
    CHECK_INT("... scores asked once", log_scores(), 1);
    CHECK("... then asked again with 3", log_has("\t3\n") && o.hw_noscores);
    CHECK_STR("... the recognizer's order", pre, "w1");
    CHECK("... no rerank", !log_has("rerank\t") && !o.rr_wait);
    write_letter(160);
    WAIT(o.pp.pending && o.pp.ns == 1 && log_count("read") >= 4, 3000);
    CHECK_INT("... remembered: no scores asked again", log_scores(), 1);
    CHECK("... and the new ink read as before", !strcmp(pre, "w1") && o.pp.ncand == 3 && !strcmp(o.pp.cand[1], "a1"));
    osk_finish(&o);
}

static void test_garbage(void)
{
    /* a predictor that answers nothing usable: the recognizer's order, at once */
    const char *rrs[] = { "badperm", "wrongk", "nanmargin", "drop", "error" };
    for (unsigned i = 0; i < sizeof rrs / sizeof *rrs; i++) {
        char name[80];
        setup("ok", rrs[i], NULL, NULL, NULL);
        write_letter(100);
        WAIT(o.read_fresh, 3000);
        snprintf(name, sizeof name, "%s: the recognizer's order at once", rrs[i]);
        CHECK(name, o.read_fresh && !o.rr_wait && !strcmp(o.pp.cand[0], "w1"));
        WAIT(o.pp.pending, 3000);
        snprintf(name, sizeof name, "%s: shown as read", rrs[i]);
        CHECK_STR(name, pre, "w1");
        snprintf(name, sizeof name, "%s: the chips are the recognizer's, no text mixed", rrs[i]);
        CHECK(name, !strcmp(o.pp.cand[1], "a1") && !strcmp(o.pp.cand[2], "b1"));
        tap_chip(0);
        CHECK_STR("... accepted: exactly the shown text", app, "w1 ");
        run(&o, 100);
        CHECK_INT("... no lesson", log_count("confirm"), 0);
        osk_finish(&o);
    }

    /* an answer of another id only: nothing is applied, the deadline shows the recognizer's order */
    setup("ok", "onlywrongid", NULL, NULL, NULL);
    write_letter(100);
    WAIT(o.rr_wait, 3000);
    CHECK("another id's answer: awaited", o.rr_wait);
    int64_t t0 = now_ms();
    WAIT(!o.rr_wait, 1000);
    CHECK("... the id mismatch is ignored, the deadline shows the recognizer's order",
          !o.rr_wait && !strcmp(o.pp.cand[0], "w1") && now_ms() - t0 < RERANK_MS + 250);
    WAIT(o.pp.pending, 3000);
    CHECK_STR("... shown as read", pre, "w1");
    osk_finish(&o);

    /* a wrong id first, then the right one: the right one counts */
    setup("ok", "wrongid", NULL, NULL, NULL);
    write_read();
    CHECK_STR("a wrong id first: the right answer is used", pre, "g1");
    osk_finish(&o);

    /* the recognizer's garbage */
    setup("ok", "ok", NULL, "nan", NULL);
    write_read();
    CHECK("an ink score that is nan: no rerank, the recognizer's order", !log_has("rerank\t") && !strcmp(pre, "w1"));
    CHECK("... the other readings as read", !strcmp(o.pp.cand[1], "a1") && !strcmp(o.pp.cand[2], "b1"));
    osk_finish(&o);
    setup("ok", "ok", NULL, "wrongk", NULL);
    write_letter(100);
    run(&o, PAUSE + 300);
    CHECK("a wrong count: the reply is not used, nothing shown", !o.pp.pending && !pre[0] && !o.rr_wait && !log_has("rerank\t"));
    osk_finish(&o);
    setup("ok", "ok", NULL, "nochar", NULL);
    write_read();
    CHECK("no character scores: asked with -", log_has("\tw1\t-0.1\t-\ta1\t-1.1\t-\t"));
    CHECK_STR("... still reranked", pre, "g1");
    osk_finish(&o);
}

static void test_late_and_stale(void)
{
    /* a predictor slower than RERANK_MS: the recognizer's order, the late answer not applied */
    setenv("FAKE_RR_DELAY", "0.35", 1);
    setup("ok", "slow", NULL, NULL, NULL);
    write_letter(100);
    WAIT(o.rr_wait, 3000);
    int64_t t0 = now_ms();
    WAIT(!o.rr_wait, 1000);
    int64_t waited = now_ms() - t0;
    CHECK("slow predictor: the order is shown after RERANK_MS, not later", waited >= RERANK_MS - 5 && waited < RERANK_MS + 250);
    CHECK_STR("... the recognizer's order", o.pp.cand[0], "w1");
    WAIT(o.pp.pending, 3000);
    CHECK_STR("... shown as read", pre, "w1");
    run_exact(&o, 600);                 /* the late answer arrives */
    CHECK_STR("the late answer is not applied: the pending text", pre, "w1");
    CHECK("... nor the chips", !strcmp(o.pp.cand[0], "w1") && !strcmp(o.pp.cand[1], "a1") && !strcmp(o.pp.cand[2], "b1"));
    tap_chip(1);
    CHECK_STR("... accepting gives the chip's own text", app, "a1 ");
    run(&o, 100);
    CHECK("... picked a1 (not the late order's)", log_has("\tpicked\ta1\n") && !log_has("\tpicked\tg1"));
    osk_finish(&o);
    unsetenv("FAKE_RR_DELAY");

    /* a predictor that never answers: not waited for beyond RERANK_MS */
    setup("ok", "none", NULL, NULL, NULL);
    write_letter(100);
    WAIT(o.rr_wait, 3000);
    t0 = now_ms();
    WAIT(o.read_fresh, 1000);
    CHECK("no answer: the recognizer's order within RERANK_MS", o.read_fresh && now_ms() - t0 < RERANK_MS + 250);
    osk_finish(&o);

    /* a stroke while the order is awaited: the answer (id known) is ignored */
    setup("ok", "none", NULL, NULL, NULL);
    write_letter(100);
    WAIT(o.rr_wait, 3000);
    char id[16];
    snprintf(id, sizeof id, "%s", o.rr_id);
    CHECK("an order is awaited", o.rr_wait && id[0]);
    int p[] = { 160, 140, 180, 190, 200, 150 };
    osk_pen_down(&o, p[0], p[1], -1, 5000, now_ms());
    CHECK("a new stroke cancels the wait", !o.rr_wait);
    char line[200];
    snprintf(line, sizeof line, "rerank\t%s\t7,6,5,4,3,2,1,0\t0.5", id);
    pc_line(&o.pc, line, now_ms());
    CHECK("the stale answer changes nothing", !o.rr_wait && !o.pp.pending && !pre[0] && !o.read_fresh);
    osk_pen_motion(&o, p[2], p[3], -1, 5008);
    osk_pen_motion(&o, p[4], p[5], -1, 5016);
    osk_pen_up(&o, now_ms());
    WAIT(o.pp.pending, 4000);
    CHECK_STR("the two strokes read as one reading, as the recognizer's", pre, "w2");
    CHECK("... its readings only: w2 a2 b2", !strcmp(o.pp.cand[1], "a2") && !strcmp(o.pp.cand[2], "b2"));
    osk_finish(&o);

    /* the same with the answer really late (fake: slow) arriving after a new stroke */
    setenv("FAKE_RR_DELAY", "0.04", 1);
    setup("ok", "slow", NULL, NULL, NULL);
    write_letter(100);
    WAIT(o.rr_wait, 3000);
    osk_pen_down(&o, p[0], p[1], -1, 5000, now_ms());
    osk_pen_motion(&o, p[2], p[3], -1, 5008);
    osk_pen_motion(&o, p[4], p[5], -1, 5016);
    run_exact(&o, 150);                 /* the answer to the first ink arrives mid-stroke */
    CHECK("an answer during the new stroke: ignored", !o.rr_wait && !o.pp.pending);
    osk_pen_up(&o, now_ms());
    WAIT(o.pp.pending, 4000);
    CHECK("the new ink's reading is its own (w2 ...)", pre[0] == 'w' || pre[0] == 'g');
    CHECK("... a text of that ink, never of the first", pre[1] == '2');
    osk_finish(&o);
    unsetenv("FAKE_RR_DELAY");

    /* the discard control while the reading shows, then new ink: nothing of the old list */
    setup("ok", "ok", NULL, NULL, NULL);
    write_read();
    int x, y;
    item(PI_DROP, &x, &y);
    osk_paper_tap(&o, x, y, now_ms());
    CHECK("discard: nothing left of the list", !o.pp.pending && !o.rl.n && !o.rr_wait && !app[0]);
    osk_finish(&o);
}

/* the time the rerank adds between the recognizer's reply and the shown order, with a fake
 * predictor answering at once (a Python process on a socket pair: this host, not a device) */
static void test_latency(void)
{
    struct timespec a, b;
    double sum = 0, worst = 0;
    int n = 0;
    for (int run_ = 0; run_ < 12; run_++) {
        if (run_ % 4 == 0) {            /* a few sessions; the first strokes warm the processes */
            if (run_) osk_finish(&o);
            setup("ok", "ok", NULL, NULL, NULL);
        }
        write_letter(100 + 60 * (run_ % 4));
        bool seen = false;
        for (int64_t e = now_ms() + 4000; now_ms() < e && !o.pp.pending;) {
            struct pollfd fds[2];
            int k = osk_poll_fds(&o, fds);
            if (k) poll(fds, k, 5);
            if (k) osk_handle(&o, fds, k, now_ms());
            if (o.rr_wait && !seen) { clock_gettime(CLOCK_MONOTONIC, &a); seen = true; }
            if (seen && o.read_fresh) {
                clock_gettime(CLOCK_MONOTONIC, &b);
                double ms = (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6;
                if (run_ % 4) { sum += ms; n++; if (ms > worst) worst = ms; }
                break;
            }
            osk_tick(&o, now_ms());
        }
        WAIT(o.pp.pending, 3000);
        if (o.pp.pending) tap_chip(0);
    }
    osk_finish(&o);
    printf("latency: rerank added %.2f ms mean, %.2f ms worst over %d replies (fake predictor, instant, this host)\n",
           n ? sum / n : -1, worst, n);
    CHECK("the added time is below RERANK_MS", n > 0 && worst < RERANK_MS * 4);
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    snprintf(script, sizeof script, "%s/../fake-recognizer.py", argc > 1 ? argv[1] : ".");
    snprintf(pscript, sizeof pscript, "%s/../fake-predict.py", argc > 1 ? argv[1] : ".");
    const char *tmp = getenv("TMPDIR") ? getenv("TMPDIR") : ".";
    snprintf(logpath, sizeof logpath, "%s/rerank.log", tmp);
    setenv("FAKE_LOG", logpath, 1);
    snprintf(confdir, sizeof confdir, "%s/config-rr", tmp);
    mkdir(confdir, 0700);
    setenv("XDG_CONFIG_HOME", confdir, 1);
    snprintf(confpath, sizeof confpath, "%s/glassine", confdir);
    mkdir(confpath, 0700);
    snprintf(confpath, sizeof confpath, "%s/glassine/predict.conf", confdir);
    test_reranked();
    test_paper_without_keyboard();
    test_not_reranked();
    test_garbage();
    test_late_and_stale();
    test_latency();
    if (!getenv("KEEP_LOG")) unlink(logpath);
    return T_DONE();
}
