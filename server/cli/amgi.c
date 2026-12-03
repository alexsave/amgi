/* amgi: the one binary. `amgi serve` is the server (cbase's process ingress with the amgi app, exactly
 * what build/amgi-serve runs); every other word is the command line an agent or a person drives amgi
 * with, as a client of that server on loopback:
 *
 *   amgi up [--key-file PATH] [--port N] [--profile NAME]   start the server in the background
 *   amgi down                                               stop it
 *   amgi status                                             the collection's state and the install's
 *   amgi install                                            install the add-ons and the note type
 *   amgi deck add NAME [--from KNOWN --to LEARNING] | amgi deck list | amgi deck remove NAME [--yes]
 *   amgi card add --deck NAME (--front TEXT --back TEXT | --text TEXT [--no-audio] | --file PATH [--no-audio]) [--from KNOWN --to LEARNING]
 *   amgi card list --deck NAME
 *   amgi card remove ID [--yes]
 *   amgi audio fill --deck NAME [--notetype N --text-field F --audio-field G --side learning|known --form sound|html]
 *   amgi starter-audio [--check] [--rerecord] [--only ja,ko] [--model M]   (dev tool, no server: server/amgi/starter_audio.c)
 *
 * Every command is a call to the running server's routes (server/amgi/routes.c) in the wire format,
 * through cbase's loopback client, so the server's handlers stay the one owner of every rule: the
 * transport and its lock check, the backup before the first write, Gemini and its rate gate. The wire
 * stays inside: what is printed is plain text, one record a line, fields split by tabs, and a write
 * prints what reading it back finds. The records:
 *   deck ID NOTES NAME KNOWN LEARNING                  (the deck's language pair, or - and - when it has none)
 *   would-remove ID NOTES CARDS SUBDECKS NAME           (deck remove without --yes: nothing deleted)
 *   removed ID NOTES CARDS DECKS NAME                   (deck remove --yes: what the delete took)
 *   would-remove ID FRONT BACK                          (card remove without --yes: nothing deleted)
 *   removed ID FRONT BACK                               (card remove --yes: the note and its cards are gone)
 *   note ID FRONT BACK CUE_AUDIO TARGET_AUDIO          (an audio field is its [sound:...] reference, or -)
 *   skip REASON PHRASE                                 (card add --file: a line not made; REASON is repeat or in-deck)
 *   fail REASON PHRASE                                 (card add --text or --file: the phrase could not be made; a --file run goes on)
 *   left REASON PHRASE                                 (card add --file: a line not reached; REASON is dailyCap, no-key, locked, not-up or limit)
 *   bulk ADDED SKIPPED FAILED NOT_DONE                 (card add --file's last line: the run's counts)
 *   filled ID | failed ID REASON                       (audio fill: a note it made the clip of, or could not)
 *   audio-fill FILLED UP_TO_DATE SKIPPED FAILED         (audio fill's last line: this run's counts)
 *   status MODE SCHEMA PID PORT PROFILE COLLECTION
 *   install READY ADDONS UP_TO_DATE NOTE_TYPE_CHECKED  (each yes, no or unknown)
 *
 * A deck carries its languages (its known and learning language): the deck's pair alone decides a card's, so card add takes
 * --from and --to only to say them once for a deck that has none (and to be told when they are not the deck's). A deck with no
 * pair is first asked to find one (from its amgi cards, or one Gemini request); only when that finds none are --from and --to
 * needed.
 *
 * card add --file PATH (- is stdin) makes a card of every phrase line of the file, as the deck page makes them of a paste
 * (ui/wire/lines.h): a line a phrase, trimmed, blank lines and [section] markers passed over; a line that repeats an earlier
 * one, or that the deck's Cue or Target already has, is skipped without asking Gemini; at most LINES_MAX lines (the rest are
 * left with "limit", exit 4); a file over LINES_MAX_BYTES is refused whole (exit 4). Each card is written as soon as it is made.
 * Gemini's rate limit is waited out and the line asked again; the day's cap stops the run (cards made stay, the lines after it
 * are left dailyCap, exit 5). --text is one phrase (the whole text) through the same make_card.
 *
 * Exit codes: 0 done; 1 anything else (amgi not up, a server error); 2 Anki has the collection (locked);
 * 3 not found (a deck, the note type, a profile, the collection); 4 a usage error (including a deck that has no languages and
 * was given none, or was given others than its own); 5 Gemini (no key, rate limited, the daily cap, or it failed).
 *
 * `up` writes server/build/amgi.pid beside this binary (tab-separated lines: pid, port, profile,
 * collection), and the server's log to server/build/amgi.log; AMGI_STATE_DIR, when set, names another
 * (existing) directory for both, so a second amgi, a test's, never sees this checkout's server. The Gemini key is only ever a path:
 * --key-file, or CBASE_ENV_FILE already in the environment, handed to the server as CBASE_ENV_FILE; in a release folder
 * (make dist: the page beside this binary, which is then the root, the pid file and the log's place too) with neither, the
 * folder's own .env.local when it is there. This program never opens that file. */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <libproc.h>
#include <mach-o/dyld.h>
#endif

#include "../amgi/amgi.h"
#include "../amgi/messages.h"
#include "lines.h"
#include "cbase/app.h"
#include "cbase/provider.h"
#include "ingress_process.h"
#include "net/https.h"
#include "util/err.h"

enum { RC_OK = 0, RC_FAIL = 1, RC_LOCKED = 2, RC_NOT_FOUND = 3, RC_USAGE = 4, RC_GEMINI = 5 };

#define LOCKED_LINE "locked: ask the user to close Anki"
#define NOT_UP_LINE "amgi is not up: run amgi up first"
#define NO_KEY_LINE \
    "gemini: no key, so nothing was generated: run amgi down, then amgi up --key-file PATH (a KEY=VALUE file with GEMINI_API_KEY)"
#define CALL_MS 120000       /* a write may back the collection up first */
#define GEN_MS 300000        /* a card: Gemini, and the rate gate's longest wait */
#define UP_WAIT_MS 20000     /* for the server to say it is listening */
#define DOWN_WAIT_MS 15000   /* for it to drain and exit */

static const char USAGE[] =
    "usage:\n"
    "  amgi up [--key-file PATH] [--port N] [--profile NAME]\n"
    "  amgi down\n"
    "  amgi status\n"
    "  amgi install\n"
    "  amgi deck add NAME [--from KNOWN --to LEARNING]   (the deck's language pair, e.g. --from en --to ko; both or neither)\n"
    "  amgi deck list\n"
    "  amgi deck remove NAME [--yes]   (without --yes: what it would remove, and nothing is deleted)\n"
    "  amgi card add --deck NAME --front TEXT --back TEXT [--from KNOWN --to LEARNING]\n"
    "  amgi card add --deck NAME --text TEXT [--from KNOWN --to LEARNING] [--no-audio]\n"
    "  amgi card add --deck NAME --file PATH [--from KNOWN --to LEARNING] [--no-audio]\n"
    "      (a card of every line of the file, - is stdin: blank lines and [section] lines passed over, a repeated line and a line the\n"
    "      deck has are skipped; one line a phrase: note, skip REASON PHRASE, fail REASON PHRASE or left REASON PHRASE, then bulk ADDED SKIPPED FAILED NOT_DONE)\n"
    "      (the deck's languages decide the card: --from and --to only set them on a deck with none, or must be the deck's own)\n"
    "  amgi card list --deck NAME\n"
    "  amgi card remove ID [--yes]     (ID is the note ID card list prints; without --yes: what it would remove, and nothing is deleted)\n"
    "  amgi audio fill --deck NAME [--notetype N --text-field F --audio-field G --side learning|known --form sound|html]\n"
    "      (the clip of every note of the deck that lacks one, in the deck's languages: with no note type, the amgi Listening notes,\n"
    "      both sides; --side is whose language the text field is in, --form the reference written, sound is [sound:x], html <audio>)\n"
    "  amgi starter-audio [--check] [--rerecord] [--only ja,ko] [--model M]   (dev: records the starter deck's clips; needs ffmpeg)\n"
    "  amgi serve        (the server in the foreground; make start runs it)\n"
    "exit: 0 ok, 1 other failure, 2 locked (Anki open), 3 not found, 4 usage, 5 Gemini\n"
    "state: amgi.pid and amgi.log are kept beside this binary, or in the directory AMGI_STATE_DIR names\n";

static int usage(const char *why) {
    if (why) fprintf(stderr, "amgi: %s\n", why);
    fputs(USAGE, stderr);
    return RC_USAGE;
}

/* ---- where things are: this binary's folder (server/build) and the repository above it ---- */
static char g_self[PATH_MAX], g_build[PATH_MAX], g_root[PATH_MAX], g_pidfile[PATH_MAX], g_log[PATH_MAX];

static int find_self(void) {
    char raw[PATH_MAX];
#ifdef __APPLE__
    uint32_t n = sizeof raw;
    if (_NSGetExecutablePath(raw, &n) != 0) return -1;
#else
    ssize_t n = readlink("/proc/self/exe", raw, sizeof raw - 1);
    if (n < 0) return -1;
    raw[n] = 0;
#endif
    if (!realpath(raw, g_self)) return -1;
    snprintf(g_build, sizeof g_build, "%s", g_self);
    char *slash = strrchr(g_build, '/');
    if (!slash) return -1;
    *slash = 0;
    /* The root, where the server reads the page and the add-ons: this binary's own folder in a
     * release (make dist: the page beside the binary), else the repository two up from server/build. */
    char page[PATH_MAX];
    snprintf(page, sizeof page, "%s/ui/out/index.html", g_build);
    if (access(page, R_OK) == 0) {
        snprintf(g_root, sizeof g_root, "%s", g_build);
    } else {
        char up[PATH_MAX];
        snprintf(up, sizeof up, "%s/../..", g_build);
        if (!realpath(up, g_root)) return -1;
    }
    /* the pid file and the log live in AMGI_STATE_DIR when it is set (a test's own, so it never meets a
     * server that is up from this checkout), and beside this binary otherwise */
    const char *state = getenv("AMGI_STATE_DIR");
    if (!state || !state[0]) state = g_build;
    snprintf(g_pidfile, sizeof g_pidfile, "%s/amgi.pid", state);
    snprintf(g_log, sizeof g_log, "%s/amgi.log", state);
    return 0;
}

/* ---- the pid file: one "key<TAB>value" line each for pid, port, profile and collection ---- */
typedef struct {
    int pid, port;
    char profile[1024], collection[PATH_MAX];
} up_state;

/* 1 and *s, 0 when there is no pid file, -1 when it is not one this program wrote. */
static int read_state(up_state *s) {
    memset(s, 0, sizeof *s);
    FILE *f = fopen(g_pidfile, "r");
    if (!f) return errno == ENOENT ? 0 : -1;
    char line[PATH_MAX + 64];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\n")] = 0;
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        *tab = 0;
        const char *v = tab + 1;
        if (!strcmp(line, "pid")) s->pid = atoi(v);
        else if (!strcmp(line, "port")) s->port = atoi(v);
        else if (!strcmp(line, "profile")) snprintf(s->profile, sizeof s->profile, "%s", v);
        else if (!strcmp(line, "collection")) snprintf(s->collection, sizeof s->collection, "%s", v);
    }
    fclose(f);
    return s->pid > 0 && s->port > 0 && s->collection[0] ? 1 : -1;
}

static int write_state(const up_state *s) {
    char tmp[PATH_MAX + 8];
    snprintf(tmp, sizeof tmp, "%s.new", g_pidfile);
    FILE *f = fopen(tmp, "w");
    if (!f) return -1;
    fprintf(f, "pid\t%d\nport\t%d\nprofile\t%s\ncollection\t%s\n", s->pid, s->port, s->profile, s->collection);
    if (fclose(f) != 0) return -1;
    return rename(tmp, g_pidfile);
}

/* Whether pid is alive and is this very binary (so a pid reused by another program is never signalled). */
static int is_ours(int pid) {
    if (pid <= 0 || (kill(pid, 0) != 0 && errno != EPERM)) return 0;
    char exe[PATH_MAX], real[PATH_MAX];
#ifdef __APPLE__
    if (proc_pidpath(pid, exe, sizeof exe) <= 0) return 0;
#else
    char link[64];
    snprintf(link, sizeof link, "/proc/%d/exe", pid);
    ssize_t n = readlink(link, exe, sizeof exe - 1);
    if (n < 0) return 0;
    exe[n] = 0;
#endif
    return realpath(exe, real) && !strcmp(real, g_self);
}

static void sleep_ms(int ms) {
    struct timespec t = {ms / 1000, (long)(ms % 1000) * 1000000L};
    nanosleep(&t, NULL);
}

/* ---- text out: one record a line, tab-separated, so a value never carries a tab or a line break ---- */
static void put(const char *p, size_t n) {
    for (size_t i = 0; i < n; i++) {
        char c = p[i];
        putchar(c == '\t' || c == '\n' || c == '\r' ? ' ' : c);
    }
}
static void put_w(wire_str w) { put(w.p ? w.p : "", w.len); }
static int weq(wire_str w, const char *s) { return w.len == strlen(s) && !memcmp(w.p, s, w.len); }

/* ---- calls to the server ---- */
static void enc_uri(buf *b, const char *s) { /* encodeURIComponent */
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || strchr("-_.!~*'()", *p))
            buf_ch(b, (char)*p);
        else buf_fmt(b, "%%%02X", *p);
    }
}

typedef struct {
    int status;
    uint8_t *p; /* the body, in the arena */
    uint32_t len;
} answer;

/* One request. 0 and *out, or RC_FAIL having said why (nothing answered on the port). */
static int call(arena *a, const up_state *s, const char *method, const char *path, int32_t send_kind, const void *send,
                int timeout_ms, answer *out) {
    buf h = {0};
    if (s->collection[0]) {
        buf_c(&h, "X-Amgi-Collection: ");
        enc_uri(&h, s->collection);
        buf_c(&h, "\r\nX-Amgi-Profile: ");
        enc_uri(&h, s->profile);
        buf_c(&h, "\r\n");
    }
    wire_buf body = {0, 0, 0};
    if (send_kind >= 0) {
        buf_c(&h, "Content-Type: " WIRE_MIME "\r\n");
        wire_encode(&body, (uint32_t)send_kind, send);
    }
    buf_ch(&h, 0);
    cb_https_response r = {0};
    int rc = cb_http_plain_request(CB_HTTPS_OTHER, "127.0.0.1", s->port, method, path, h.p, body.p, body.len, timeout_ms, &r);
    buf_free(&h);
    free(body.p);
    if (rc != CB_OK) {
        if (r.fail == CB_HTTPS_FAIL_CONNECT) fprintf(stderr, "%s (nothing answers on port %d)\n", NOT_UP_LINE, s->port);
        else fprintf(stderr, "amgi: %s %s: %s\n", method, path, r.why);
        cb_https_response_free(&r);
        return RC_FAIL;
    }
    out->status = r.status;
    out->len = (uint32_t)r.body.len;
    out->p = (uint8_t *)ar_dup(a, r.body.p ? (const char *)r.body.p : "", r.body.len);
    cb_https_response_free(&r);
    return 0;
}

/* The answer as a kind's struct, or NULL when it is not one whole message of that kind. */
static void *as_kind(arena *a, const answer *x, uint32_t kind) {
    uint32_t room = wire_room(kind, x->p, x->len);
    if (room == WIRE_NONE) return NULL;
    void *out = ar_alloc(a, wire_schema_of(kind)->size);
    wire_decode(kind, x->p, x->len, out, ar_alloc(a, room + 8));
    return out;
}

/* A failed answer, said on stderr: its exit code. */
static int failed(arena *a, const answer *x, const char *what) {
    const wire_error *e = as_kind(a, x, WK_ERROR);
    if (!e) {
        fprintf(stderr, "amgi: %s: %d ", what, x->status);
        fwrite(x->p, 1, x->len, stderr);
        fputc('\n', stderr);
        return x->status == 404 ? RC_NOT_FOUND : RC_FAIL;
    }
    if (e->mode == WIRE_MODE_LOCKED) return fputs(LOCKED_LINE "\n", stderr), RC_LOCKED;
    if (weq(e->error, MISSING_KEY_MESSAGE)) return fputs(NO_KEY_LINE "\n", stderr), RC_GEMINI;
    if (e->daily_cap) {
        fprintf(stderr, "gemini: the day's quota is spent (dailyCap): stop and tell the user. %.*s\n", (int)e->error.len, e->error.p);
        return RC_GEMINI;
    }
    if (x->status == 429)
        return fprintf(stderr, "gemini: rate limited, retryAfterMs=%u: %.*s\n", e->retry_after_ms, (int)e->error.len, e->error.p),
               RC_GEMINI;
    fprintf(stderr, "amgi: %s: %.*s\n", what, (int)e->error.len, e->error.p);
    if (e->mode == WIRE_MODE_NOT_FOUND || x->status == 404) return RC_NOT_FOUND;
    return RC_FAIL;
}

/* A GET of kind: the struct, or NULL with *rc said. */
static void *get(arena *a, const up_state *s, const char *path, uint32_t kind, int *rc) {
    answer x;
    if ((*rc = call(a, s, "GET", path, -1, NULL, CALL_MS, &x))) return NULL;
    if (x.status != 200) return *rc = failed(a, &x, path), NULL;
    void *out = as_kind(a, &x, kind);
    if (!out) fprintf(stderr, "amgi: GET %s answered something other than %s\n", path, wire_kind_name(kind)), *rc = RC_FAIL;
    return out;
}
/* A write of send_kind answered by kind. */
static void *send_call(arena *a, const up_state *s, const char *method, const char *path, uint32_t send_kind,
                       const void *send, uint32_t kind, int timeout_ms, int *rc, answer *raw) {
    answer x;
    if ((*rc = call(a, s, method, path, (int32_t)send_kind, send, timeout_ms, &x))) return NULL;
    if (raw) *raw = x;
    if (x.status != 200) return *rc = failed(a, &x, path), NULL;
    void *out = as_kind(a, &x, kind);
    if (!out) fprintf(stderr, "amgi: %s %s answered something other than %s\n", method, path, wire_kind_name(kind)), *rc = RC_FAIL;
    return out;
}

/* The state of a running `amgi up`, or RC_FAIL having said there is none. */
static int need_up(up_state *s) {
    int r = read_state(s);
    if (r <= 0 || !is_ours(s->pid)) return fputs(NOT_UP_LINE "\n", stderr), RC_FAIL;
    return 0;
}

/* ---- arguments: --name VALUE or --name=VALUE ---- */
typedef struct {
    const char *name;
    const char **value; /* NULL: a switch */
    int *on;
} opt;
static int parse_opts(int argc, char **argv, int from, opt *opts, size_t nopts, const char **positional) {
    for (int i = from; i < argc; i++) {
        const char *arg = argv[i];
        if (strncmp(arg, "--", 2) != 0) {
            if (positional && !*positional) {
                *positional = arg;
                continue;
            }
            fprintf(stderr, "amgi: unexpected argument: %s\n", arg);
            return -1;
        }
        const char *eq = strchr(arg, '=');
        size_t n = eq ? (size_t)(eq - arg) : strlen(arg);
        opt *o = NULL;
        for (size_t k = 0; k < nopts && !o; k++)
            if (strlen(opts[k].name) == n && !strncmp(opts[k].name, arg, n)) o = &opts[k];
        if (!o) return fprintf(stderr, "amgi: unknown option: %.*s\n", (int)n, arg), -1;
        if (!o->value) {
            if (eq) return fprintf(stderr, "amgi: %s takes no value\n", o->name), -1;
            *o->on = 1;
            continue;
        }
        if (eq) *o->value = eq + 1;
        else if (i + 1 < argc) *o->value = argv[++i];
        else return fprintf(stderr, "amgi: %s needs a value\n", o->name), -1;
    }
    return 0;
}

/* ---- up and down ---- */
static void stop(int pid) {
    kill(pid, SIGTERM);
    for (int waited = 0; waited < DOWN_WAIT_MS; waited += 50) {
        if (waitpid(pid, NULL, WNOHANG) == pid || (kill(pid, 0) != 0 && errno == ESRCH)) return;
        sleep_ms(50);
    }
}

/* The port in the server's startup line in the log ("cbase: listening 127.0.0.1:3000 http://..."), or 0. */
static int listening_port(void) {
    FILE *f = fopen(g_log, "r");
    if (!f) return 0;
    char line[1024];
    int port = 0;
    while (!port && fgets(line, sizeof line, f)) {
        const char *at = strstr(line, "cbase: listening ");
        if (at != line) continue;
        const char *addr = at + strlen("cbase: listening ");
        const char *end = strchr(addr, ' ');
        const char *colon = NULL;
        for (const char *p = addr; p < (end ? end : addr + strlen(addr)); p++)
            if (*p == ':') colon = p;
        if (colon) port = atoi(colon + 1);
    }
    fclose(f);
    return port;
}

static void show_log(void) {
    FILE *f = fopen(g_log, "r");
    if (!f) return;
    char line[1024];
    while (fgets(line, sizeof line, f)) fprintf(stderr, "  %s", line);
    fclose(f);
}

static int cmd_up(int argc, char **argv) {
    const char *key_file = NULL, *port_s = NULL, *profile = NULL;
    opt opts[] = {{"--key-file", &key_file, NULL}, {"--port", &port_s, NULL}, {"--profile", &profile, NULL}};
    if (parse_opts(argc, argv, 2, opts, 3, NULL)) return usage(NULL);
    up_state s;
    int have = read_state(&s);
    if (have > 0 && is_ours(s.pid)) {
        printf("amgi up: already running pid=%d port=%d profile=%s collection=%s\n", s.pid, s.port, s.profile, s.collection);
        return RC_OK;
    }
    if (have != 0) unlink(g_pidfile); /* a stale one: its server is gone */
    int port = 3000;
    if (port_s) {
        char *end;
        long v = strtol(port_s, &end, 10);
        if (*end || v < 0 || v > 65535) return usage("--port takes a number from 0 to 65535 (0: any free port)");
        port = (int)v;
    }
    char key[PATH_MAX] = "";
    char dot_env[PATH_MAX];
    snprintf(dot_env, sizeof dot_env, "%s/.env.local", g_root);
    struct stat dot_sb;
    /* A release folder (the page beside this binary) with no --key-file and no CBASE_ENV_FILE: its
     * .env.local, where the page tells people to put their key. Only there: in a checkout the
     * repository's .env.local is a developer's real key, and a test's `up` must never reach it. */
    const char *env_file = getenv("CBASE_ENV_FILE");
    if (!key_file && !(env_file && env_file[0]) && !strcmp(g_root, g_build) && stat(dot_env, &dot_sb) == 0 &&
        S_ISREG(dot_sb.st_mode))
        key_file = dot_env;
    if (key_file) {
        struct stat sb;
        /* stat only: the file is the server's to read, never this program's */
        if (stat(key_file, &sb) != 0 || !S_ISREG(sb.st_mode) || !realpath(key_file, key)) {
            fprintf(stderr, "amgi: --key-file %s: no such file\n", key_file);
            return RC_USAGE;
        }
    }
    int log = open(g_log, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (log < 0) return fprintf(stderr, "amgi: cannot write %s: %s\n", g_log, strerror(errno)), RC_FAIL;
    pid_t pid = fork();
    if (pid < 0) return fprintf(stderr, "amgi: fork: %s\n", strerror(errno)), RC_FAIL;
    if (pid == 0) {
        setsid();
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) dup2(devnull, 0);
        dup2(log, 1);
        dup2(log, 2);
        if (chdir(g_root) != 0) _exit(126);
        char listen[64];
        snprintf(listen, sizeof listen, "127.0.0.1:%d", port); /* loopback only */
        setenv("CBASE_LISTEN", listen, 1);
        if (key[0]) setenv("CBASE_ENV_FILE", key, 1);
        char *args[] = {g_self, "serve", NULL};
        execv(g_self, args);
        _exit(127);
    }
    close(log);
    int bound = 0;
    for (int waited = 0; !bound && waited < UP_WAIT_MS; waited += 50) {
        if (waitpid(pid, NULL, WNOHANG) == pid) {
            fprintf(stderr, "amgi up: the server did not start; its log (%s):\n", g_log);
            show_log();
            return RC_FAIL;
        }
        bound = listening_port();
        if (!bound) sleep_ms(50);
    }
    if (!bound) {
        stop(pid);
        fprintf(stderr, "amgi up: the server did not say it was listening within %ds; its log is %s\n", UP_WAIT_MS / 1000, g_log);
        return RC_FAIL;
    }

    /* Which collection: the profile asked for, or the one profile there is. */
    arena a = {0};
    int rc = RC_OK;
    memset(&s, 0, sizeof s);
    s.pid = pid;
    s.port = bound;
    const wire_profiles *p = get(&a, &s, "/api/anki/profiles", WK_PROFILES, &rc);
    const wire_profile *chosen = NULL;
    if (p) {
        for (uint32_t i = 0; i < p->nprofiles && profile && !chosen; i++)
            if (weq(p->profiles[i].name, profile)) chosen = &p->profiles[i];
        if (!profile && p->nprofiles == 1) chosen = &p->profiles[0];
        if (!chosen) {
            if (!p->nprofiles)
                fprintf(stderr, "amgi up: no Anki profile under %.*s: Anki makes one the first time it opens\n", (int)p->base_dir.len,
                        p->base_dir.p);
            else {
                if (profile) fprintf(stderr, "amgi up: no profile named %s; the profiles are:\n", profile);
                else fputs("amgi up: several profiles: pass --profile NAME, one of:\n", stderr);
                for (uint32_t i = 0; i < p->nprofiles; i++) fprintf(stderr, "  %.*s\n", (int)p->profiles[i].name.len, p->profiles[i].name.p);
            }
            rc = p->nprofiles && !profile ? RC_USAGE : RC_NOT_FOUND;
        }
    }
    if (chosen) {
        snprintf(s.profile, sizeof s.profile, "%.*s", (int)chosen->name.len, chosen->name.p);
        snprintf(s.collection, sizeof s.collection, "%.*s", (int)chosen->collection_path.len, chosen->collection_path.p);
        /* The server's own check of the file (a -wal or -shm beside it is Anki's, the SQLite header). */
        const wire_status *st = get(&a, &s, "/api/anki/status", WK_STATUS, &rc);
        if (st && st->mode != WIRE_MODE_DIRECT) {
            if (st->mode == WIRE_MODE_LOCKED) fputs(LOCKED_LINE "\n", stderr), rc = RC_LOCKED;
            else if (st->mode == WIRE_MODE_NOT_FOUND) fprintf(stderr, "amgi up: no collection at %s\n", s.collection), rc = RC_NOT_FOUND;
            else if (st->mode == WIRE_MODE_DAMAGED) fputs("amgi up: " MSG_DAMAGED "\n", stderr), rc = RC_FAIL;
            else fprintf(stderr, "amgi up: the collection is %s, not one amgi can write\n", wire_mode_name(st->mode)), rc = RC_FAIL;
        }
    }
    ar_free(&a);
    if (rc != RC_OK) {
        stop(pid);
        return rc;
    }
    if (write_state(&s) != 0) {
        stop(pid);
        return fprintf(stderr, "amgi up: cannot write %s: %s\n", g_pidfile, strerror(errno)), RC_FAIL;
    }
    printf("amgi up pid=%d port=%d profile=%s collection=%s\n", s.pid, s.port, s.profile, s.collection);
    return RC_OK;
}

static int cmd_down(int argc, char **argv) {
    (void)argv;
    if (argc > 2) return usage("down takes no arguments");
    up_state s;
    int have = read_state(&s);
    if (have == 0) return puts("amgi down: not running"), RC_OK;
    if (have < 0 || !is_ours(s.pid)) {
        /* Never signal a pid this file names unless it is this binary: it may be reused by anything. */
        unlink(g_pidfile);
        puts("amgi down: not running (removed a stale pid file)");
        return RC_OK;
    }
    stop(s.pid);
    if (kill(s.pid, 0) == 0 && is_ours(s.pid))
        return fprintf(stderr, "amgi down: pid %d did not exit within %ds\n", s.pid, DOWN_WAIT_MS / 1000), RC_FAIL;
    unlink(g_pidfile);
    printf("amgi down pid=%d\n", s.pid);
    return RC_OK;
}

/* ---- status and install ---- */
static const char *yn(uint32_t v) { return v == 1 ? "yes" : v == 0 ? "no" : "unknown"; }

static int print_install(arena *a, const up_state *s) {
    int rc;
    const wire_install_state *i = get(a, s, "/api/anki/install", WK_INSTALL_STATE, &rc);
    if (!i) return rc;
    printf("install\t%s\t%s\t%s\t%s\n", yn(i->ready), yn(i->installed),
           yn(i->up_to_date), yn(i->collection_checked));
    return RC_OK;
}

static int cmd_status(int argc, char **argv) {
    (void)argv;
    if (argc > 2) return usage("status takes no arguments");
    up_state s;
    int rc = need_up(&s);
    if (rc) return rc;
    arena a = {0};
    const wire_status *st = get(&a, &s, "/api/anki/status", WK_STATUS, &rc);
    if (st) {
        printf("status\t%s\t%u\t%d\t%d\t", wire_mode_name(st->mode), st->schema_version, s.pid, s.port);
        put(s.profile, strlen(s.profile));
        putchar('\t');
        put(s.collection, strlen(s.collection));
        putchar('\n');
        rc = print_install(&a, &s);
        if (!rc && st->mode == WIRE_MODE_LOCKED) fputs(LOCKED_LINE "\n", stderr), rc = RC_LOCKED;
    }
    ar_free(&a);
    return rc;
}

static int cmd_install(int argc, char **argv) {
    (void)argv;
    if (argc > 2) return usage("install takes no arguments");
    up_state s;
    int rc = need_up(&s);
    if (rc) return rc;
    arena a = {0};
    wire_q_install q = {{"", 0}};
    const wire_installed *r = send_call(&a, &s, "POST", "/api/anki/install", WK_Q_INSTALL, &q, WK_INSTALLED, CALL_MS, &rc, NULL);
    if (r) {
        fprintf(stderr, "amgi: %.*s\n", (int)r->message.len, r->message.p);
        rc = print_install(&a, &s);
    }
    ar_free(&a);
    return rc;
}

/* ---- decks ---- */
static void print_deck(const wire_deck *d) {
    printf("deck\t%lld\t%u\t", (long long)d->id, d->note_count);
    put_w(d->name);
    putchar('\t');
    if (d->known.len) put_w(d->known), putchar('\t'), put_w(d->learning);
    else fputs("-\t-", stdout);
    putchar('\n');
}

static const wire_deck *find_deck(const wire_decks *ds, const char *name) {
    for (uint32_t i = 0; i < ds->ndecks; i++)
        if (weq(ds->decks[i].name, name)) return &ds->decks[i];
    return NULL;
}

/* deck remove NAME [--yes]: the deck by its exact name. Without --yes, GET /decks/:id, which changes
 * nothing, says what a delete would take; with it, DELETE /decks/:id, then the deck list to show it gone. */
static int deck_remove(int argc, char **argv) {
    const char *name = NULL;
    int yes = 0;
    opt opts[] = {{"--yes", NULL, &yes}};
    if (parse_opts(argc, argv, 3, opts, 1, &name) || !name || !name[0]) return usage("deck remove takes one NAME, and --yes to delete");
    up_state s;
    int rc = need_up(&s);
    if (rc) return rc;
    arena a = {0};
    const wire_decks *ds = get(&a, &s, "/api/anki/decks", WK_DECKS, &rc);
    if (!ds) goto out;
    const wire_deck *d = NULL;
    int matches = 0;
    for (uint32_t i = 0; i < ds->ndecks; i++)
        if (weq(ds->decks[i].name, name)) d = &ds->decks[i], matches++;
    if (!matches) {
        fprintf(stderr, "amgi: no deck named \"%s\" (the name must match exactly): nothing deleted\n", name);
        rc = RC_NOT_FOUND;
        goto out;
    }
    if (matches > 1) {
        fprintf(stderr, "amgi: %d decks are named \"%s\": nothing deleted\n", matches, name);
        rc = RC_USAGE;
        goto out;
    }
    if (d->id == 1) {
        fputs("amgi: the Default deck cannot be removed (Anki would only empty it): nothing deleted\n", stderr);
        rc = RC_USAGE;
        goto out;
    }
    char path[96];
    snprintf(path, sizeof path, "/api/anki/decks/%lld", (long long)d->id);
    if (!yes) {
        const wire_deck_summary *w = get(&a, &s, path, WK_DECK_SUMMARY, &rc);
        if (!w) goto out;
        printf("would-remove\t%lld\t%u\t%u\t%u\t", (long long)w->id, w->notes, w->cards, w->subdecks);
        put_w(w->name);
        putchar('\n');
        fputs("amgi: nothing was deleted; run it again with --yes to delete the deck, its subdecks and their cards\n", stderr);
        goto out;
    }
    answer x;
    if ((rc = call(&a, &s, "DELETE", path, -1, NULL, CALL_MS, &x))) goto out;
    if (x.status != 200) {
        rc = failed(&a, &x, path);
        goto out;
    }
    const wire_deck_removed *r = as_kind(&a, &x, WK_DECK_REMOVED);
    if (!r) {
        fprintf(stderr, "amgi: DELETE %s answered something other than deck_removed\n", path);
        rc = RC_FAIL;
        goto out;
    }
    /* the read-back: the deck list no longer has it */
    const wire_decks *after = get(&a, &s, "/api/anki/decks", WK_DECKS, &rc);
    if (!after) goto out;
    for (uint32_t i = 0; i < after->ndecks; i++)
        if (after->decks[i].id == r->id) {
            fprintf(stderr, "amgi: deck %lld was removed but the deck list still shows it\n", (long long)r->id);
            rc = RC_FAIL;
            goto out;
        }
    printf("removed\t%lld\t%u\t%u\t%u\t", (long long)r->id, r->notes, r->cards, r->decks);
    put_w(r->name);
    putchar('\n');
out:
    ar_free(&a);
    return rc;
}

static int cmd_deck(int argc, char **argv) {
    if (argc < 3) return usage("deck takes add NAME, list or remove NAME");
    if (!strcmp(argv[2], "remove")) return deck_remove(argc, argv);
    up_state s;
    int rc;
    if (!strcmp(argv[2], "list")) {
        if (argc > 3) return usage("deck list takes no arguments");
        if ((rc = need_up(&s))) return rc;
        arena a = {0};
        const wire_decks *ds = get(&a, &s, "/api/anki/decks", WK_DECKS, &rc);
        for (uint32_t i = 0; ds && i < ds->ndecks; i++) print_deck(&ds->decks[i]);
        ar_free(&a);
        return rc;
    }
    if (strcmp(argv[2], "add") != 0) return usage("deck takes add NAME, list or remove NAME");
    const char *name = NULL, *from = NULL, *to = NULL;
    opt opts[] = {{"--from", &from, NULL}, {"--to", &to, NULL}};
    if (parse_opts(argc, argv, 3, opts, 2, &name)) return usage(NULL);
    if (!name || !name[0]) return usage("deck add takes one NAME (quote it when it has spaces; A::B is subdeck B of A)");
    if (!from != !to) return usage("--from and --to come together: give both (the deck's known and learning language) or neither");
    if (from) {
        /* the server owns this rule for every client; asking it here only keeps a refused pair from leaving a deck made without one */
        arena v = {0};
        str why = amgi_languages_refusal(&v, str_c(from), str_c(to));
        if (why.n) {
            fprintf(stderr, "amgi: %.*s: no deck was made\n", (int)why.n, why.p);
            ar_free(&v);
            return RC_USAGE;
        }
        ar_free(&v);
    }
    if ((rc = need_up(&s))) return rc;
    arena a = {0};
    wire_q_deck_name q = {{name, (uint32_t)strlen(name)}};
    const wire_deck_created *made = send_call(&a, &s, "POST", "/api/anki/decks", WK_Q_DECK_NAME, &q, WK_DECK_CREATED, CALL_MS, &rc, NULL);
    if (made && from) {
        /* the pair goes to the deck the server made or found (the codes were checked above, so the server refusing now is a race or a bug) */
        char path[96];
        snprintf(path, sizeof path, "/api/anki/decks/%lld/languages", (long long)made->id);
        wire_q_deck_languages pair = {{from, (uint32_t)strlen(from)}, {to, (uint32_t)strlen(to)}};
        if (!send_call(&a, &s, "PUT", path, WK_Q_DECK_LANGUAGES, &pair, WK_DECK_LANGUAGES, CALL_MS, &rc, NULL)) made = NULL;
    }
    if (made) {
        /* the read-back: the deck as the list now shows it */
        const wire_decks *ds = get(&a, &s, "/api/anki/decks", WK_DECKS, &rc);
        const wire_deck *d = NULL;
        for (uint32_t i = 0; ds && i < ds->ndecks && !d; i++)
            if (ds->decks[i].id == made->id) d = &ds->decks[i];
        if (d) {
            print_deck(d);
            if (!made->created) fputs("amgi: the deck was already there\n", stderr);
        } else if (ds) {
            fprintf(stderr, "amgi: deck %lld was made but the deck list does not show it\n", (long long)made->id), rc = RC_FAIL;
        }
    }
    ar_free(&a);
    return rc;
}

/* ---- cards ---- */
typedef struct {
    const wire_notetype *nt;
    amgi_fields idx;
} listening;

/* The amgi Listening note type and its fields, found by name as the app finds them (amgi_field_indexes). */
static int find_listening(arena *a, const wire_notetypes *nts, listening *out) {
    for (uint32_t i = 0; i < nts->nnotetypes; i++) {
        const wire_notetype *w = &nts->notetypes[i];
        if (!weq(w->name, AMGI_NOTETYPE_NAME)) continue;
        col_notetype c = {0};
        c.id = w->id;
        c.name = amgi_str(w->name);
        c.nfields = w->field_names.n;
        c.fields = ar_alloc(a, (c.nfields + 1) * sizeof(str));
        for (size_t f = 0; f < c.nfields; f++) c.fields[f] = amgi_str(w->field_names.v[f]);
        *out = (listening){w, amgi_field_indexes(a, &c)};
        return out->idx.cue >= 0 && out->idx.target >= 0;
    }
    return 0;
}

/* note ID FRONT BACK CUE_AUDIO TARGET_AUDIO: an amgi Listening note's Cue and Target and its two
 * clips' references (each "-" when there is none), and any other note's first two fields. */
static void print_note(const wire_note *n, const listening *l) {
    int amgi = l->nt && n->notetype_id == l->nt->id;
    int front = amgi ? l->idx.cue : 0, back = amgi ? l->idx.target : 1;
    printf("note\t%lld\t", (long long)n->id);
    if ((uint32_t)front < n->fields.n) put_w(n->fields.v[front]);
    putchar('\t');
    if ((uint32_t)back < n->fields.n) put_w(n->fields.v[back]);
    int clips[2] = {amgi ? l->idx.cue_audio : -1, amgi ? l->idx.target_audio : -1};
    for (int k = 0; k < 2; k++) {
        putchar('\t');
        if (clips[k] >= 0 && (uint32_t)clips[k] < n->fields.n && n->fields.v[clips[k]].len) put_w(n->fields.v[clips[k]]);
        else putchar('-');
    }
    putchar('\n');
}

/* The deck named NAME, and the note types, for a card command. */
static int card_context(arena *a, const up_state *s, const char *deck, const wire_deck **d, const wire_notetypes **nts) {
    int rc;
    const wire_decks *ds = get(a, s, "/api/anki/decks", WK_DECKS, &rc);
    if (!ds) return rc;
    if (!(*d = find_deck(ds, deck))) {
        fprintf(stderr, "amgi: no deck named \"%s\": amgi deck list shows the decks, amgi deck add makes one\n", deck);
        return RC_NOT_FOUND;
    }
    *nts = get(a, s, "/api/anki/notetypes", WK_NOTETYPES, &rc);
    return *nts ? RC_OK : rc;
}

/* Prints every note in deck d (or only the note `only`), a page of 200 at a time: 0, or the exit code. */
static int each_note(arena *a, const up_state *s, const wire_deck *d, const listening *l, int64_t only) {
    int found = 0;
    for (uint32_t offset = 0;;) {
        char path[128];
        snprintf(path, sizeof path, "/api/anki/decks/%lld/notes?offset=%u&limit=200", (long long)d->id, offset);
        int rc;
        const wire_notes *ns = get(a, s, path, WK_NOTES, &rc);
        if (!ns) return rc;
        for (uint32_t i = 0; i < ns->nnotes; i++)
            if (!only || ns->notes[i].id == only) print_note(&ns->notes[i], l), found = 1;
        if (!ns->has_more || !ns->nnotes || (only && found)) break;
        offset += ns->nnotes;
    }
    if (only && !found) return fprintf(stderr, "amgi: note %lld was added but reading the deck back does not show it\n", (long long)only), RC_FAIL;
    return RC_OK;
}

/* ---- making cards of phrases: what the deck page's box does with what is typed or pasted into it
 * (ui/src/form.c, then the run in ui/src/bulk.c), one phrase after another (the server's one rate gate
 * owns every wait) ----
 * card add --text makes one phrase (the whole text) and card add --file makes a phrase of each line of a
 * file; both go through make_cards, and every phrase through make_card.
 * A file is read as the box reads a paste (ui/wire/lines.h): a line a phrase, trimmed, blank lines and
 * [section] markers passed over, a line the file already had (by its dedupe key) skipped, at most
 * LINES_MAX_BYTES of text and LINES_MAX phrases. A phrase whose key the deck's Cue or Target field
 * already has is skipped, with no Gemini call. Each card is written the moment it is made, so a run
 * that stops leaves what it made in the deck. Every phrase gets one line:
 *   note ...                  made and written (the note as reading it back finds it)
 *   skip REASON PHRASE        repeat (an earlier line of the file) or in-deck
 *   fail REASON PHRASE        this phrase could not be made or written; the run goes on
 *   left REASON PHRASE        not made, because the run stopped (dailyCap, locked, no-key, not-up)
 *                             or the phrase is past the LINES_MAX limit (limit)
 * then, for --file, bulk ADDED SKIPPED FAILED NOT_DONE. */
typedef struct {
    arena *a;
    const up_state *s;
    const wire_deck *d;
    const listening *l;
    wire_q_card_text q;  /* the deck and the clips asked for; user_input is set per phrase */
    wire_str known;      /* the deck's known language: each note's CueLanguage field */
    wire_str learning;   /* the deck's learning language: each note's TargetLanguage field */
    wire_str *keys;      /* the deck's Cue and Target values' dedupe keys */
    uint32_t nkeys;
    uint32_t added, skipped, failed, left;
    const char *stop;    /* why the run stopped (the reason its left lines give), or NULL */
    int stop_rc, fail_rc;
} card_run;

static void record(const char *kind, const char *reason, size_t rn, wire_str phrase) {
    printf("%s\t", kind);
    put(reason, rn);
    putchar('\t');
    put_w(phrase);
    putchar('\n');
    fflush(stdout);
}
static void skip(card_run *r, const char *reason, wire_str phrase) { r->skipped++, record("skip", reason, strlen(reason), phrase); }
static void left(card_run *r, const char *reason, wire_str phrase) { r->left++, record("left", reason, strlen(reason), phrase); }
static void fail(card_run *r, int rc, wire_str why, wire_str phrase) {
    r->failed++;
    if (rc == RC_GEMINI || !r->fail_rc) r->fail_rc = rc; /* a Gemini failure decides the exit */
    record("fail", why.p, why.len, phrase);
}
/* The run stops: this phrase and every one after it is left. */
static void stop_run(card_run *r, const char *reason, int rc, wire_str phrase) {
    r->stop = reason;
    r->stop_rc = rc;
    left(r, reason, phrase);
}
static wire_str ws_z(const char *z) { return (wire_str){z, (uint32_t)strlen(z)}; }

/* The deck's Cue and Target values, as dedupe keys (bulk.c keys_answered). A field the server does not
 * answer for is, as on the page, nothing known to be there: every phrase is made. */
static void deck_keys(card_run *r) {
    int fields[2] = {r->l->idx.cue, r->l->idx.target};
    for (int k = 0; k < 2; k++) {
        if (fields[k] < 0) continue;
        char path[192];
        snprintf(path, sizeof path, "/api/anki/decks/%lld/notes/field-values?notetypeId=%lld&fieldIndex=%d", (long long)r->d->id,
                 (long long)r->l->nt->id, fields[k]);
        int rc;
        const wire_field_values *v = get(r->a, r->s, path, WK_FIELD_VALUES, &rc);
        if (!v) {
            fputs("amgi: warning: the deck's cards could not be read, so no phrase is checked against them\n", stderr);
            continue;
        }
        wire_str *grown = ar_alloc(r->a, (r->nkeys + v->values.n + 1) * sizeof *grown);
        if (r->nkeys) memcpy(grown, r->keys, r->nkeys * sizeof *grown);
        r->keys = grown;
        for (uint32_t i = 0; i < v->values.n; i++) {
            char *dst = ar_alloc(r->a, v->values.v[i].len + 1);
            r->keys[r->nkeys++] = (wire_str){dst, lines_key(dst, v->values.v[i])};
        }
    }
}
static int in_deck(const card_run *r, wire_str phrase) {
    char *dst = ar_alloc(r->a, phrase.len + 1);
    uint32_t n = lines_key(dst, phrase);
    for (uint32_t i = 0; i < r->nkeys; i++)
        if (r->keys[i].len == n && !memcmp(r->keys[i].p, dst, n)) return 1;
    return 0;
}

static uint32_t whole_seconds(uint32_t ms) { return ms < 1000 ? 1 : (ms + 999) / 1000; } /* bulk.c seconds */

/* POST /card-text for one phrase, Gemini's limits handled as the deck page's run handles them
 * (bulk.c line_answered), the one place the command line does: a 429 with dailyCap stops the run;
 * a 429 with notStarted (nothing was spent) is waited out for its retryAfterMs and asked again, as
 * often as it comes; any other 429 with a retryAfterMs is waited out too, while the waits this
 * phrase has made stay within the server's maxWaitMs, past which the phrase fails. The card, or
 * NULL having failed the phrase or stopped the run. */
static const wire_card_text *card_text(card_run *r, wire_str phrase) {
    r->q.user_input = phrase;
    uint32_t budget = 0;
    for (;;) {
        answer x;
        if (call(r->a, r->s, "POST", "/api/anki/card-text", WK_Q_CARD_TEXT, &r->q, GEN_MS, &x))
            return stop_run(r, "not-up", RC_FAIL, phrase), NULL;
        if (x.status == 200) {
            const wire_card_text *t = as_kind(r->a, &x, WK_CARD_TEXT);
            if (!t) fail(r, RC_FAIL, ws_z("card-text answered something other than card_text"), phrase);
            return t;
        }
        const wire_error *e = as_kind(r->a, &x, WK_ERROR);
        if (!e) return fail(r, RC_FAIL, ws_z(ar_fmt(r->a, "card-text answered HTTP %d", x.status)), phrase), NULL;
        if (e->mode == WIRE_MODE_LOCKED) return fputs(LOCKED_LINE "\n", stderr), stop_run(r, "locked", RC_LOCKED, phrase), NULL;
        if (weq(e->error, MISSING_KEY_MESSAGE)) return fputs(NO_KEY_LINE "\n", stderr), stop_run(r, "no-key", RC_GEMINI, phrase), NULL;
        if (e->daily_cap) {
            fprintf(stderr, "gemini: the day's quota is spent (dailyCap): stop and tell the user. %.*s\n", (int)e->error.len, e->error.p);
            return stop_run(r, "dailyCap", RC_GEMINI, phrase), NULL;
        }
        if (x.status == 429 && e->retry_after_ms != WIRE_NONE) {
            uint32_t wait = e->retry_after_ms;
            if (!e->not_started) {
                if (e->max_wait_ms != WIRE_NONE && budget + wait > e->max_wait_ms) {
                    const char *why = ar_fmt(r->a,
                                             "Gave up on Gemini's rate limit: this line already waited %us, and another %us would pass its %us limit",
                                             (budget + 500) / 1000, whole_seconds(wait), e->max_wait_ms / 1000);
                    return fail(r, RC_GEMINI, ws_z(why), phrase), NULL;
                }
                budget += wait;
            }
            fprintf(stderr, "amgi: Gemini's rate limit (%s): waiting %ums, then asking again: %.*s\n",
                    e->not_started ? "notStarted" : "started", wait, (int)phrase.len, phrase.p);
            sleep_ms((int)wait);
            continue;
        }
        return fail(r, x.status == 404 ? RC_NOT_FOUND : x.status >= 500 || x.status == 429 ? RC_GEMINI : RC_FAIL, e->error, phrase), NULL;
    }
}

/* One phrase into a card in the deck: made, written at once, and read back. */
static void make_card(card_run *r, wire_str phrase) {
    const wire_card_text *t = card_text(r, phrase);
    if (!t) return;
    const listening *l = r->l;
    size_t nf = l->nt->field_names.n;
    wire_str *fields = ar_alloc(r->a, (nf + 1) * sizeof *fields);
    for (size_t f = 0; f < nf; f++) fields[f] = (wire_str){"", 0};
    fields[l->idx.cue] = t->front_text;
    fields[l->idx.target] = t->back_text;
    if (l->idx.target_audio >= 0) fields[l->idx.target_audio] = t->audio.reference;
    if (l->idx.cue_audio >= 0) fields[l->idx.cue_audio] = t->cue_audio.reference;
    if (l->idx.target_language >= 0) fields[l->idx.target_language] = r->learning;
    if (l->idx.cue_language >= 0) fields[l->idx.cue_language] = r->known;
    wire_str fb = lines_trim(t->front_text), bb = lines_trim(t->back_text);
    if (fb.len == bb.len && !memcmp(fb.p, bb.p, fb.len))
        fprintf(stderr, "amgi: warning: both sides came back the same (the model echoed instead of translating): %.*s\n",
                (int)phrase.len, phrase.p);
    wire_q_note n = {r->d->id, l->nt->id, {fields, (uint32_t)nf}, {NULL, 0}, r->learning, l->idx.target, {NULL, 0}};
    answer x;
    if (call(r->a, r->s, "POST", "/api/anki/notes", WK_Q_NOTE, &n, CALL_MS, &x)) return stop_run(r, "not-up", RC_FAIL, phrase);
    const wire_note_added *added = x.status == 200 ? as_kind(r->a, &x, WK_NOTE_ADDED) : NULL;
    if (!added) {
        const wire_error *e = x.status == 200 ? NULL : as_kind(r->a, &x, WK_ERROR);
        if (e && e->mode == WIRE_MODE_LOCKED) return fputs(LOCKED_LINE "\n", stderr), stop_run(r, "locked", RC_LOCKED, phrase);
        return fail(r, x.status == 404 ? RC_NOT_FOUND : RC_FAIL, e ? e->error : ws_z(ar_fmt(r->a, "notes answered HTTP %d", x.status)), phrase);
    }
    int rc = each_note(r->a, r->s, r->d, l, added->note_id);
    if (rc) return fail(r, rc, ws_z(ar_fmt(r->a, "written as note %lld, but reading it back failed", (long long)added->note_id)), phrase);
    r->added++;
}

/* The exit code of a run: what stopped it, else what failed, else what was left past the limit. */
static int run_rc(const card_run *r, int limit) { return r->stop ? r->stop_rc : r->failed ? r->fail_rc : limit ? RC_USAGE : RC_OK; }

/* --text: the whole text is one phrase. */
static int make_one(card_run *r, const char *text) {
    make_card(r, ws_z(text));
    return run_rc(r, 0);
}

/* --file: the phrases of the text, each made, skipped or left, in order, then the bulk line. */
static int make_cards(card_run *r, const char *text, size_t len) {
    deck_keys(r);
    lines_reader lr;
    lines_open(&lr, text, (uint32_t)len, ar_alloc(r->a, len + 1));
    wire_str phrase;
    int kind, limit = 0;
    while ((kind = lines_next(&lr, &phrase)) != LINE_END) {
        if (kind == LINE_REPEAT) skip(r, "repeat", phrase);
        else if (lr.cards > LINES_MAX) limit = 1, left(r, "limit", phrase);
        else if (in_deck(r, phrase)) skip(r, "in-deck", phrase);
        else if (r->stop) left(r, r->stop, phrase);
        else make_card(r, phrase);
    }
    if (limit) fprintf(stderr, "amgi: one run makes at most %u phrases: the ones left with \"limit\" were not made; run them again\n", LINES_MAX);
    printf("bulk\t%u\t%u\t%u\t%u\n", r->added, r->skipped, r->failed, r->left);
    return run_rc(r, limit);
}

/* The text of --file PATH (- is stdin), whole: NULL having said why when it can not be read or is
 * longer than the deck page's box takes. */
static char *read_phrases(arena *a, const char *path, size_t *len, int *rc) {
    FILE *f = strcmp(path, "-") ? fopen(path, "rb") : stdin;
    if (!f) return fprintf(stderr, "amgi: --file %s: %s\n", path, strerror(errno)), *rc = RC_USAGE, NULL;
    char *text = ar_alloc(a, LINES_MAX_BYTES + 2);
    size_t n = fread(text, 1, LINES_MAX_BYTES + 1, f);
    int bad = ferror(f);
    if (f != stdin) fclose(f);
    if (bad) return fprintf(stderr, "amgi: --file %s: could not be read\n", path), *rc = RC_USAGE, NULL;
    if (n > LINES_MAX_BYTES)
        return fprintf(stderr, "amgi: --file %s is longer than %u bytes, more than one run takes: split it\n", path, LINES_MAX_BYTES),
               *rc = RC_USAGE, NULL;
    text[n] = 0;
    *len = n;
    return text;
}

/* GET /notes/:id: 0 with *n the note, or 0 with *n NULL when the server says there is no such note (a 404 it
 * answered as an error: a 404 that is not one, an older server's "no such route", is a failure), or the exit
 * code of a failure said on stderr. */
static int read_note(arena *a, const up_state *s, const char *path, const wire_note_one **n) {
    answer x;
    int rc = call(a, s, "GET", path, -1, NULL, CALL_MS, &x);
    *n = NULL;
    if (rc) return rc;
    if (x.status == 404 && as_kind(a, &x, WK_ERROR)) return 0;
    if (x.status != 200) return failed(a, &x, path);
    if (!(*n = as_kind(a, &x, WK_NOTE))) {
        fprintf(stderr, "amgi: GET %s answered something other than %s\n", path, wire_kind_name(WK_NOTE));
        return RC_FAIL;
    }
    return 0;
}

/* card remove ID [--yes]: the note card list prints. Without --yes it only says what a delete would take;
 * with it, DELETE /notes/:id (the note, its cards and their review history), then a read-back that it is gone. */
static int card_remove(int argc, char **argv) {
    const char *arg = NULL;
    int yes = 0;
    opt opts[] = {{"--yes", NULL, &yes}};
    if (parse_opts(argc, argv, 3, opts, 1, &arg) || !arg || !arg[0]) return usage("card remove takes one note ID (from card list), and --yes to delete");
    char *end;
    errno = 0;
    long long id = strtoll(arg, &end, 10);
    if (*end || errno || id <= 0 || arg[0] == '+') return usage("card remove takes a note ID: the number card list prints after note");
    up_state s;
    int rc = need_up(&s);
    if (rc) return rc;
    arena a = {0};
    char path[96];
    snprintf(path, sizeof path, "/api/anki/notes/%lld", id);
    const wire_note_one *one;
    if ((rc = read_note(&a, &s, path, &one))) goto out;
    if (!one) {
        fprintf(stderr, "amgi: no note %lld (card list shows the note IDs): nothing deleted\n", id);
        rc = RC_NOT_FOUND;
        goto out;
    }
    const wire_note *n = &one->note;
    const wire_notetypes *nts = get(&a, &s, "/api/anki/notetypes", WK_NOTETYPES, &rc);
    if (!nts) goto out;
    listening l = {0};
    find_listening(&a, nts, &l);
    int amgi = l.nt && n->notetype_id == l.nt->id;
    int front = amgi ? l.idx.cue : 0, back = amgi ? l.idx.target : 1;
    if (yes) {
        answer x;
        if ((rc = call(&a, &s, "DELETE", path, -1, NULL, CALL_MS, &x))) goto out;
        if (x.status != 200) {
            rc = failed(&a, &x, path);
            goto out;
        }
        if (!as_kind(&a, &x, WK_NOTE_CHANGED)) {
            fprintf(stderr, "amgi: DELETE %s answered something other than note_changed\n", path);
            rc = RC_FAIL;
            goto out;
        }
        arena b = {0}; /* the read-back: the server answers 404 for it now */
        const wire_note_one *gone;
        rc = read_note(&b, &s, path, &gone);
        if (!rc && gone) fprintf(stderr, "amgi: note %lld was removed but the server still has it\n", id), rc = RC_FAIL;
        ar_free(&b);
        if (rc) goto out;
    }
    printf("%s\t%lld\t", yes ? "removed" : "would-remove", id);
    if ((uint32_t)front < n->fields.n) put_w(n->fields.v[front]);
    putchar('\t');
    if ((uint32_t)back < n->fields.n) put_w(n->fields.v[back]);
    putchar('\n');
    if (!yes) fputs("amgi: nothing was deleted; run it again with --yes to delete the note, its cards and their review history\n", stderr);
out:
    ar_free(&a);
    return rc;
}

/* The pair a card add goes on in: the deck's, or the one found for it, or the one it was told. 0 and *known, *learning, or the
 * exit code with the reason said (nothing has been added). A deck with no pair is asked to find one (the server reads its amgi
 * cards, then makes one Gemini request, and stores only what is certain); when that stores none, --from and --to are the
 * explicit choice and are stored; without them the guess, if any, is said and the exit is a usage error. A deck that has a pair
 * is never changed here: --from or --to that are not its own are refused. */
static int deck_pair(arena *a, const up_state *s, const wire_deck *d, const char *from, const char *to, wire_str *known,
                     wire_str *learning) {
    int rc;
    *known = d->known, *learning = d->learning;
    wire_str guess_known = {"", 0}, guess_learning = {"", 0};
    if (!known->len) {
        char path[96];
        snprintf(path, sizeof path, "/api/anki/decks/%lld/languages/detect", (long long)d->id);
        const wire_deck_languages_found *f = send_call(a, s, "POST", path, (uint32_t)-1, NULL, WK_DECK_LANGUAGES_FOUND, GEN_MS, &rc, NULL);
        if (!f) return rc;
        if (f->stored) {
            *known = f->known, *learning = f->learning;
            arena v = {0};
            str names = amgi_pair_names(&v, amgi_str(f->known), amgi_str(f->learning));
            fprintf(stderr, "amgi: deck \"%.*s\" had no languages: found %.*s (from %.*s) and stored them\n", (int)d->name.len, d->name.p,
                    (int)names.n, names.p, (int)f->found_by.len, f->found_by.p);
            ar_free(&v);
        } else {
            guess_known = f->known, guess_learning = f->learning;
        }
    }
    if (!known->len) {
        if (!from || !to) {
            fputs("amgi: the deck has no languages yet: pass --from and --to", stderr);
            if (guess_known.len || guess_learning.len) {
                fputs(" (a guess: --from ", stderr);
                fwrite(guess_known.len ? guess_known.p : "?", 1, guess_known.len ? guess_known.len : 1, stderr);
                fputs(" --to ", stderr);
                fwrite(guess_learning.len ? guess_learning.p : "?", 1, guess_learning.len ? guess_learning.len : 1, stderr);
                fputc(')', stderr);
            }
            fputs(": nothing added\n", stderr);
            return RC_USAGE;
        }
        arena v = {0};
        str why = amgi_languages_refusal(&v, str_c(from), str_c(to));
        if (why.n) {
            fprintf(stderr, "amgi: %.*s: nothing added\n", (int)why.n, why.p);
            ar_free(&v);
            return RC_USAGE;
        }
        ar_free(&v);
        char path[96];
        snprintf(path, sizeof path, "/api/anki/decks/%lld/languages", (long long)d->id);
        wire_q_deck_languages pair = {{from, (uint32_t)strlen(from)}, {to, (uint32_t)strlen(to)}};
        const wire_deck_languages *set = send_call(a, s, "PUT", path, WK_Q_DECK_LANGUAGES, &pair, WK_DECK_LANGUAGES, CALL_MS, &rc, NULL);
        if (!set) return rc;
        *known = set->known, *learning = set->learning;
        return RC_OK;
    }
    if ((from && !weq(*known, from)) || (to && !weq(*learning, to))) {
        arena v = {0};
        str names = amgi_pair_names(&v, amgi_str(*known), amgi_str(*learning));
        fprintf(stderr, "amgi: deck \"%.*s\" is %.*s, not what --from/--to say: nothing added (the deck's languages decide the card)\n",
                (int)d->name.len, d->name.p, (int)names.n, names.p);
        ar_free(&v);
        return RC_USAGE;
    }
    return RC_OK;
}

static int cmd_card(int argc, char **argv) {
    if (argc >= 3 && !strcmp(argv[2], "remove")) return card_remove(argc, argv);
    if (argc < 3 || (strcmp(argv[2], "add") && strcmp(argv[2], "list"))) return usage("card takes add, list or remove ID");
    int add = !strcmp(argv[2], "add");
    const char *deck = NULL, *front = NULL, *back = NULL, *text = NULL, *file = NULL, *from = NULL, *to = NULL;
    int no_audio = 0;
    opt opts[] = {{"--deck", &deck, NULL}, {"--front", &front, NULL}, {"--back", &back, NULL},   {"--text", &text, NULL},
                  {"--file", &file, NULL}, {"--from", &from, NULL},   {"--to", &to, NULL},       {"--no-audio", NULL, &no_audio}};
    if (parse_opts(argc, argv, 3, opts, add ? 8 : 1, NULL)) return usage(NULL);
    if (!deck || !deck[0]) return usage("--deck NAME is required");
    int manual = front || back;
    if (add) {
        if (manual && (text || file || no_audio)) return usage("give --front and --back, or --text, or --file, not several");
        if (manual && (!front || !back || !front[0] || !back[0])) return usage("--front and --back are both required");
        if (text && file) return usage("give --text or --file, not both");
        if (!manual && (!(text || file) || (text && !text[0]) || (file && !file[0]))) return usage("card add needs --front and --back, or --text, or --file PATH");
        if ((from && !from[0]) || (to && !to[0])) return usage("--from and --to take a language code");
    }
    arena a = {0};
    int rc = RC_OK;
    size_t file_len = 0;
    /* the file is read first: a missing or too long one is a usage error whether or not amgi is up */
    if (file && !(text = read_phrases(&a, file, &file_len, &rc))) goto out;
    up_state s;
    if ((rc = need_up(&s))) goto out;
    const wire_deck *d;
    const wire_notetypes *nts;
    listening l = {0};
    if ((rc = card_context(&a, &s, deck, &d, &nts))) goto out;
    int have_listening = find_listening(&a, nts, &l);
    if (!add) {
        rc = each_note(&a, &s, d, &l, 0);
        goto out;
    }
    if (!have_listening) {
        fputs("amgi: this collection has no \"" AMGI_NOTETYPE_NAME "\" note type, so amgi is not installed in it: "
              "ask the user, and with their yes run amgi install\n", stderr);
        rc = RC_NOT_FOUND;
        goto out;
    }
    wire_str known, learning;
    if ((rc = deck_pair(&a, &s, d, from, to, &known, &learning))) goto out;
    if (!manual) {
        card_run r = {.a = &a, .s = &s, .d = d, .l = &l, .known = known, .learning = learning,
                      .q = {{"", 0}, d->id, (uint8_t)(no_audio ? 0 : 1), 0 /* unwatched */}};
        rc = file ? make_cards(&r, text, file_len) : make_one(&r, text);
        goto out;
    }
    size_t nf = l.nt->field_names.n;
    wire_str *fields = ar_alloc(&a, (nf + 1) * sizeof *fields);
    for (size_t f = 0; f < nf; f++) fields[f] = (wire_str){"", 0};
    fields[l.idx.cue] = (wire_str){front, (uint32_t)strlen(front)};
    fields[l.idx.target] = (wire_str){back, (uint32_t)strlen(back)};
    if (l.idx.target_language >= 0) fields[l.idx.target_language] = learning;
    if (l.idx.cue_language >= 0) fields[l.idx.cue_language] = known;
    wire_q_note n = {d->id, l.nt->id, {fields, (uint32_t)nf}, {NULL, 0}, learning, l.idx.target, {NULL, 0}};
    const wire_note_added *added = send_call(&a, &s, "POST", "/api/anki/notes", WK_Q_NOTE, &n, WK_NOTE_ADDED, CALL_MS, &rc, NULL);
    if (added) rc = each_note(&a, &s, d, &l, added->note_id);
out:
    ar_free(&a);
    return rc;
}

/* ---- audio fill ---- */
/* A field of a note type by its name (exact, else ignoring case), or -1. */
static int field_index(const wire_notetype *nt, const char *name) {
    for (uint32_t i = 0; i < nt->field_names.n; i++)
            if (weq(nt->field_names.v[i], name)) return (int)i;
    for (uint32_t i = 0; i < nt->field_names.n; i++) {
        wire_str f = nt->field_names.v[i];
        if (f.len == strlen(name) && !strncasecmp(f.p, name, f.len)) return (int)i;
    }
    return -1;
}

/* POST /notes/:id/audio-fill, waiting out Gemini's per-minute limit as the server's answer says (retryAfterMs, exactly): 0 and the
 * note filled, 1 and *why for a note it could not fill (said on the record, the run goes on), or the exit code of a run that must
 * stop (the day's quota, no key, a locked collection) with the reason said. */
static int fill_one(arena *a, const up_state *s, int64_t note, const wire_q_fill *q, wire_str *why, int *stop) {
    char path[96];
    snprintf(path, sizeof path, "/api/anki/notes/%lld/audio-fill", (long long)note);
    *stop = 0;
    for (int waits = 0;; waits++) {
        answer x;
        int rc = call(a, s, "POST", path, WK_Q_FILL, q, GEN_MS, &x);
        if (rc) return *stop = 1, rc;
        if (x.status == 200 && as_kind(a, &x, WK_NOTE_CHANGED)) return 0;
        if (x.status == 200) return *why = (wire_str){"the answer was not a note_changed", 33}, 1;
        const wire_error *e = as_kind(a, &x, WK_ERROR);
        if (e && x.status == 429 && !e->daily_cap && e->retry_after_ms != WIRE_NONE && waits < 20) {
            fprintf(stderr, "amgi: waiting %ums as Gemini's rate gate asks, then trying again\n", e->retry_after_ms);
            sleep_ms((int)e->retry_after_ms);
            continue;
        }
        /* A note that is gone, or that Gemini could not make a clip for, is that note's failure; anything else (no key, the day's
         * quota, a limit that does not lift, a locked collection, a refused request) would be every note's, so the run stops. */
        if (!e || (x.status != 404 && x.status < 500) || weq(e->error, MISSING_KEY_MESSAGE)) return *stop = 1, failed(a, &x, path);
        *why = e->error;
        return 1;
    }
}

/* audio fill --deck NAME [--notetype N --text-field F --audio-field G --side learning|known --form sound|html]: the clip of every note of
 * the deck that lacks one, a note at a time. Without a note type it is the amgi Listening notes, both sides. A line per note:
 *   filled ID
 *   failed ID REASON
 * and a last line, audio-fill FILLED UP_TO_DATE SKIPPED FAILED, the counts of this run (the notes found up to date, and the notes
 * that cannot have a clip, are counted by the plan and not listed). */
static int audio_fill(int argc, char **argv) {
    const char *deck = NULL, *notetype = NULL, *text_field = NULL, *audio_field = NULL, *side = NULL, *form = NULL;
    opt opts[] = {{"--deck", &deck, NULL},        {"--notetype", &notetype, NULL}, {"--text-field", &text_field, NULL},
                  {"--audio-field", &audio_field, NULL}, {"--side", &side, NULL},  {"--form", &form, NULL}};
    if (parse_opts(argc, argv, 3, opts, 6, NULL)) return usage(NULL);
    if (!deck || !deck[0]) return usage("--deck NAME is required");
    int fields_given = notetype || text_field || audio_field || side || form;
    if (fields_given && (!notetype || !text_field || !audio_field))
            return usage("--notetype, --text-field and --audio-field come together (and --side and --form are for them); give none for the amgi Listening notes");
    if (side && strcmp(side, "learning") && strcmp(side, "known")) return usage("--side is learning or known");
    if (form && strcmp(form, "sound") && strcmp(form, "html")) return usage("--form is sound or html");
    up_state s;
    int rc = need_up(&s);
    if (rc) return rc;
    arena a = {0};
    const wire_deck *d;
    const wire_notetypes *nts;
    if ((rc = card_context(&a, &s, deck, &d, &nts))) goto out;
    if (!d->known.len) {
        str why = amgi_no_languages_refusal();
        fprintf(stderr, "amgi: %.*s\n", (int)why.n, why.p);
        rc = RC_USAGE;
        goto out;
    }
    wire_q_fill q = {d->id, 0, WIRE_ABSENT, WIRE_ABSENT, {"both", 4}, {"html", 4}};
    if (fields_given) {
        const wire_notetype *nt = NULL;
        for (uint32_t i = 0; i < nts->nnotetypes && !nt; i++)
                if (weq(nts->notetypes[i].name, notetype)) nt = &nts->notetypes[i];
        if (!nt) {
            fprintf(stderr, "amgi: no note type named \"%s\" (the name must match exactly)\n", notetype);
            rc = RC_NOT_FOUND;
            goto out;
        }
        int text = field_index(nt, text_field), audio = field_index(nt, audio_field);
        if (text < 0 || audio < 0) {
            fprintf(stderr, "amgi: note type \"%s\" has no field named \"%s\"; its fields are:", notetype, text < 0 ? text_field : audio_field);
            for (uint32_t i = 0; i < nt->field_names.n; i++) {
                fputc(' ', stderr);
                fwrite(nt->field_names.v[i].p, 1, nt->field_names.v[i].len, stderr);
            }
            fputc('\n', stderr);
            rc = RC_NOT_FOUND;
            goto out;
        }
        const char *sd = side ? side : "learning", *fm = form ? form : "sound";
        q = (wire_q_fill){d->id, nt->id, text, audio, {sd, (uint32_t)strlen(sd)}, {fm, (uint32_t)strlen(fm)}};
    } else {
        listening l = {0};
        if (!find_listening(&a, nts, &l)) {
            fputs("amgi: this collection has no \"" AMGI_NOTETYPE_NAME "\" note type: name the fields to fill with --notetype, --text-field and --audio-field\n", stderr);
            rc = RC_NOT_FOUND;
            goto out;
        }
        q.notetype_id = l.nt->id;
    }
    char path[96];
    snprintf(path, sizeof path, "/api/anki/decks/%lld/audio-plan", (long long)d->id);
    const wire_fill_plan *plan = send_call(&a, &s, "POST", path, WK_Q_FILL, &q, WK_FILL_PLAN, CALL_MS, &rc, NULL);
    if (!plan) goto out;
    uint32_t filled = 0, failed_notes = 0;
    for (uint32_t i = 0; i < plan->nto_fill; i++) {
        arena one = {0};
        wire_str why = {"", 0};
        int stop;
        int r = fill_one(&one, &s, plan->to_fill[i].id, &q, &why, &stop);
        if (stop) {
            ar_free(&one);
            rc = r;
            goto out;
        }
        if (r == 0) {
            printf("filled\t%lld\n", (long long)plan->to_fill[i].id);
            filled++;
        } else {
            printf("failed\t%lld\t", (long long)plan->to_fill[i].id);
            put_w(why);
            putchar('\n');
            failed_notes++;
        }
        fflush(stdout);
        ar_free(&one);
    }
    printf("audio-fill\t%u\t%u\t%u\t%u\n", filled, plan->up_to_date, plan->skipped, failed_notes);
    if (failed_notes) rc = RC_GEMINI;
out:
        ar_free(&a);
        return rc;
}

static int cmd_audio(int argc, char **argv) {
    if (argc < 3 || strcmp(argv[2], "fill")) return usage("audio takes fill");
    return audio_fill(argc, argv);
}

int main(int argc, char **argv) {
    /* The server itself: cbase's serve, as build/amgi-serve runs it. */
    if (argc >= 2 && !strcmp(argv[1], "serve")) return cb_process_main(&cb_provider_local, cb_main_app, argc, argv);
    if (argc < 2) return usage(NULL);
    if (!strcmp(argv[1], "help") || !strcmp(argv[1], "--help") || !strcmp(argv[1], "-h")) return fputs(USAGE, stdout), RC_OK;
    if (find_self()) return fprintf(stderr, "amgi: cannot find this program's own path\n"), RC_FAIL;
    const char *c = argv[1];
    if (!strcmp(c, "up")) return cmd_up(argc, argv);
    if (!strcmp(c, "down")) return cmd_down(argc, argv);
    if (!strcmp(c, "status")) return cmd_status(argc, argv);
    if (!strcmp(c, "install")) return cmd_install(argc, argv);
    if (!strcmp(c, "deck")) return cmd_deck(argc, argv);
    if (!strcmp(c, "card")) return cmd_card(argc, argv);
    if (!strcmp(c, "audio")) return cmd_audio(argc, argv);
    if (!strcmp(c, "starter-audio")) return amgi_starter_audio(argc, argv, g_root);
    fprintf(stderr, "amgi: no command %s\n", c);
    return usage(NULL);
}
