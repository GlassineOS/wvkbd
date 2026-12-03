/* Host test of the predictor client (predict.c) against fake-predict.py: a working
 * predictor, a slow one, one that crashes, one that sends garbage, one that answers with
 * stale ids, one that hangs, one that speaks version 1, a missing one; with
 * GLASSINE_PREDICT set, the real glassine-predict too (no base model: learned words). */
#define _GNU_SOURCE
#include <math.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include "../../predict.h"
#include "t.h"

static struct pc_words got;
static int calls;
static int64_t got_ms;
static int64_t now_ms(void);
static void on_words(void *d, const struct pc_words *w) { got = *w; calls++; got_ms = now_ms(); }

static int64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

/* the keyboard's loop for ms milliseconds */
static void run(struct pc *c, int ms)
{
    int64_t end = now_ms() + ms;
    for (int64_t now; (now = now_ms()) < end;) {
        struct pollfd fds[2];
        int n = pc_poll_fds(c, fds);
        int64_t d = pc_next_deadline(c);
        int64_t until = d >= 0 && d < end ? d : end;
        int wait = until > now ? (int)(until - now) : 0;
        if (n) poll(fds, n, wait); else usleep(wait * 1000);
        now = now_ms();
        if (n) pc_handle(c, fds, n, now);
        pc_tick(c, now);
    }
}

static char *fake[] = { "python3", "-u", NULL, NULL };

static void with_mode(const char *mode)
{
    setenv("FAKE_MODE", mode, 1);
    calls = 0;
    memset(&got, 0, sizeof got);
}

static int rr_calls, rr_k;
static bool rr_has;
static int rr_order[PC_RERANK_MAX];
static char rr_id[16];
static void on_rerank(void *d, const char *id, int k, const int *order, int64_t now)
{
    rr_calls++;
    rr_k = k;
    rr_has = order != NULL;
    snprintf(rr_id, sizeof rr_id, "%s", id);
    for (int i = 0; order && i < k; i++) rr_order[i] = order[i];
}

static bool rerank3(struct pc *c)
{
    const char *t[3] = { "ab", "a\tb", "ac" };
    double ink[3] = { -0.1, -1.0, -2.0 }, chr[3] = { -0.5, NAN, -0.7 };
    return pc_rerank(c, "en", "normal", "en", "I say ", 6, 3, t, ink, chr, now_ms());
}

static bool predict(struct pc *c, const char *before, const char *word)
{
    return pc_predict(c, "en", "normal", before, strlen(before), word, strlen(word), now_ms());
}

int main(int argc, char **argv)
{
    static char script[512];
    snprintf(script, sizeof script, "%s/../fake-predict.py", argc > 1 ? argv[1] : ".");
    fake[2] = script;
    struct pc c;

    /* a working predictor */
    with_mode("ok");
    pc_init(&c, fake, on_words, NULL);
    CHECK("not started before the first request", c.pid == 0 && c.restarts == 0);
    int64_t t0 = now_ms();
    CHECK("predict sent", predict(&c, "I say ", "hel"));
    run(&c, 600);
    CHECK_INT("ok: three words", got.n, 3);
    CHECK_STR("ok: the best first", got.word[0], "hela");
    CHECK_STR("ok: its language (v2)", got.lang[0], "xx");
    CHECK_INT("ok: contract version 3", c.version, 3);
    CHECK("ok: answered within 300 ms (the fake starts in that time too)", got_ms - t0 < 300);
    /* only the newest request's answer counts */
    calls = 0;
    predict(&c, "", "a");
    predict(&c, "", "ab");
    run(&c, 300);
    CHECK_STR("newest request wins", got.word[0], "aba");
    CHECK("an older answer was not shown", calls == 1);
    CHECK("learn sent", pc_learn(&c, "en", "normal", "I ", 2, "say", 3, "", now_ms()));
    CHECK("remove sent", pc_remove(&c, "en", "teh", now_ms()));
    run(&c, 200);
    pc_stop(&c);

    /* a slow one: the list empties after PC_SLOW_MS, the late answer to the newest is shown */
    with_mode("slow");
    setenv("FAKE_DELAY", "0.9", 1);
    pc_init(&c, fake, on_words, NULL);
    predict(&c, "", "x");
    t0 = now_ms();
    got.n = 9;
    run(&c, PC_SLOW_MS + 150);
    CHECK_INT("slow: emptied", got.n, 0);
    CHECK("slow: the request never blocked", now_ms() - t0 < PC_SLOW_MS + 400);
    run(&c, 900);
    CHECK_INT("slow: the newest answer still shown when it comes", got.n, 3);
    pc_stop(&c);

    /* a crash: empty, then started again after the backoff */
    with_mode("crash");
    pc_init(&c, fake, on_words, NULL);
    got.n = 9;
    predict(&c, "", "x");
    run(&c, 300);
    CHECK_INT("crash: empty", got.n, 0);
    CHECK("crash: forgotten", c.pid == 0 && c.to < 0);
    CHECK("crash: no restart before the backoff", !predict(&c, "", "y") && c.restarts == 1);
    run(&c, PC_BACKOFF_MS + 50);
    with_mode("ok");
    CHECK("crash: started again after the backoff", predict(&c, "", "y") && c.restarts == 2);
    run(&c, 300);
    CHECK_INT("crash: words again", got.n, 3);
    pc_stop(&c);
    /* repeated crashes: the backoff doubles */
    with_mode("crash");
    pc_init(&c, fake, on_words, NULL);
    predict(&c, "", "x");
    run(&c, 200);
    int b1 = c.backoff_ms;
    run(&c, PC_BACKOFF_MS + 50);
    predict(&c, "", "x");
    run(&c, 200);
    CHECK("crash: the backoff doubles", c.backoff_ms == 2 * b1);
    pc_stop(&c);

    /* garbage: nothing shown, the client keeps going; then an empty list */
    with_mode("garbage");
    pc_init(&c, fake, on_words, NULL);
    calls = 0;
    predict(&c, "", "x");
    run(&c, 200);
    CHECK_INT("garbage: nothing taken as words", calls, 0);
    run(&c, PC_SLOW_MS);
    CHECK("garbage: then empty", calls == 1 && got.n == 0);
    CHECK("garbage: still running", c.pid > 0);
    pc_stop(&c);

    /* stale ids: never shown */
    with_mode("stale");
    pc_init(&c, fake, on_words, NULL);
    calls = 0;
    predict(&c, "", "a");
    run(&c, 100);
    predict(&c, "", "b");
    run(&c, 200);
    CHECK("stale: an older or unknown id is not shown", calls == 0 || got.n == 0);
    pc_stop(&c);

    /* hang: empty after PC_SLOW_MS, stopped and restarted after PC_HUNG_MS */
    with_mode("hang");
    pc_init(&c, fake, on_words, NULL);
    t0 = now_ms();
    predict(&c, "", "x");
    run(&c, PC_SLOW_MS + 100);
    CHECK_INT("hang: empty", got.n, 0);
    int64_t d = pc_next_deadline(&c);
    CHECK("hang: a deadline to give up on it", d > 0 && d - t0 <= PC_HUNG_MS + 50);
    pid_t p = c.pid;
    run(&c, PC_HUNG_MS - PC_SLOW_MS);
    CHECK("hang: stopped", c.pid == 0 && p > 0);
    pc_stop(&c);

    /* version 1 */
    with_mode("v1");
    pc_init(&c, fake, on_words, NULL);
    predict(&c, "", "x");
    run(&c, 300);
    CHECK("v1: words without languages", got.n == 3 && !strcmp(got.word[1], "xb") && !got.lang[0][0]);
    pc_stop(&c);

    /* rerank: version 3; the order as the fake gives it (reversed), once; an older request's
     * answer dropped; too late (RERANK_MS) none; a version 2 predictor: not sent */
    with_mode("ok");
    setenv("FAKE_RR", "ok", 1);
    setenv("FAKE_RR_ORDER", "2,1,0", 1);
    pc_init(&c, fake, on_words, NULL);
    pc_on_rerank(&c, on_rerank);
    rr_calls = 0;
    CHECK("rerank: refused until the predictor said its version", !rerank3(&c));
    predict(&c, "", "x");
    run(&c, 300);
    CHECK("rerank: sent with version 3", rerank3(&c));
    run(&c, 100);
    CHECK("rerank: answered once, with the order", rr_calls == 1 && rr_has && rr_k == 3 && rr_order[0] == 2 &&
           rr_order[1] == 1 && rr_order[2] == 0);
    CHECK("rerank: nothing awaited now", !c.rr_want[0] && pc_next_deadline(&c) < 0);
    rr_calls = 0;
    rerank3(&c);
    rerank3(&c);
    CHECK("rerank: a newer request replaces the older", c.rr_want[0] && strcmp(c.rr_want, "k0"));
    run(&c, 100);
    CHECK("rerank: only the newest answered", rr_calls == 1 && rr_has);
    rr_calls = 0;
    rerank3(&c);
    pc_rerank_forget(&c);
    run(&c, 100);
    CHECK("rerank: forgotten: no callback", rr_calls == 0);
    const char *one[1] = { "a" };
    double z[1] = { 0 };
    CHECK("rerank: more than 16 or none refused", !pc_rerank(&c, "en", "normal", NULL, "", 0, 0, one, z, NULL, now_ms()) &&
                                                  !pc_rerank(&c, "en", "normal", NULL, "", 0, 17, one, z, NULL, now_ms()));
    CHECK("rerank: a reading without scores or language is sent", pc_rerank(&c, "en", "normal", NULL, "", 0, 1, one, z, NULL, now_ms()));
    run(&c, 100);
    pc_stop(&c);
    /* slow: RERANK_MS from the request, then none; the late answer is not used */
    setenv("FAKE_RR", "slow", 1);
    setenv("FAKE_RR_DELAY", "0.3", 1);
    pc_init(&c, fake, on_words, NULL);
    pc_on_rerank(&c, on_rerank);
    predict(&c, "", "x");
    run(&c, 300);
    rr_calls = 0;
    t0 = now_ms();
    rerank3(&c);
    int64_t dl = pc_next_deadline(&c);
    CHECK("rerank: a deadline RERANK_MS after the request", dl >= t0 && dl - t0 <= RERANK_MS + 5);
    run(&c, RERANK_MS + 40);
    CHECK("rerank: too late: no order", rr_calls == 1 && !rr_has);
    run(&c, 500);
    CHECK("rerank: the late answer is not delivered", rr_calls == 1);
    pc_stop(&c);
    unsetenv("FAKE_RR_DELAY");
    /* garbage answers: none to use, at once */
    const char *bad[] = { "badperm", "wrongk", "nanmargin", "drop", "error", "onlywrongid" };
    for (unsigned i = 0; i < sizeof bad / sizeof *bad; i++) {
        setenv("FAKE_RR", bad[i], 1);
        pc_init(&c, fake, on_words, NULL);
        pc_on_rerank(&c, on_rerank);
        predict(&c, "", "x");
        run(&c, 300);
        rr_calls = 0;
        t0 = now_ms();
        rerank3(&c);
        run(&c, RERANK_MS + 60);
        char name[80];
        snprintf(name, sizeof name, "rerank %s: no order, once", bad[i]);
        CHECK(name, rr_calls == 1 && !rr_has);
        pc_stop(&c);
    }
    unsetenv("FAKE_RR");
    unsetenv("FAKE_RR_ORDER");
    /* a predictor of version 2 or 1 */
    with_mode("v2");
    pc_init(&c, fake, on_words, NULL);
    pc_on_rerank(&c, on_rerank);
    predict(&c, "", "x");
    run(&c, 300);
    CHECK("rerank: version 2: not sent", c.version == 2 && !rerank3(&c));
    pc_stop(&c);

    /* missing */
    char *missing[] = { "glassine-predict-not-there", NULL };
    pc_init(&c, missing, on_words, NULL);
    CHECK("missing: nothing sent, no crash", !predict(&c, "", "x"));
    pc_stop(&c);

    /* the real predictor, when built (GLASSINE_PREDICT=path): a word learned twice is suggested */
    const char *real = getenv("GLASSINE_PREDICT");
    if (real && *real) {
        static char dir[600];            /* (the Makefile's TMPDIR: inside the checkout) */
        snprintf(dir, sizeof dir, "%s/predict-XXXXXX", getenv("TMPDIR") ? getenv("TMPDIR") : ".");
        if (mkdtemp(dir)) setenv("XDG_DATA_HOME", dir, 1);
        setenv("XDG_CONFIG_HOME", getenv("XDG_DATA_HOME"), 1);
        setenv("GLASSINE_PREDICT_MODELS", getenv("XDG_DATA_HOME"), 1);   /* no model */
        char *rv[] = { (char *)real, NULL };
        pc_init(&c, rv, on_words, NULL);
        pc_learn(&c, "en", "normal", "", 0, "glassine", 8, "", now_ms());
        pc_learn(&c, "en", "normal", "the ", 4, "glassine", 8, "", now_ms());
        predict(&c, "the ", "gla");
        run(&c, 500);
        CHECK("real predictor: contract version 2 or 3", c.version >= 2);
        CHECK("real predictor: a learned word is suggested", got.n >= 1 && !strcmp(got.word[0], "glassine"));
        CHECK_STR("real predictor: with its language", got.lang[0], "en");
        pc_remove(&c, "en", "glassine", now_ms());
        predict(&c, "the ", "glas");
        run(&c, 500);
        CHECK("real predictor: a removed word is gone", got.n == 0 || strcmp(got.word[0], "glassine"));
        pc_stop(&c);
        usleep(200000);
    } else {
        printf("skip the real predictor (GLASSINE_PREDICT unset)\n");
    }
    return T_DONE();
}
