/* The amgi app on cbase serve: what replaces ui/server/serve.mjs and the route modules under src/server/api/anki.
 *
 * It is one product library (server/Makefile's APP_EXTRA_SRC, beside the collection core), and
 * server/app/amgi_app.c only declares the cb_app over it. The pieces:
 *   web.c       a request's settings headers, the wire answers, the plain answers, query strings and
 *               JavaScript's Number() (ui/server/serve.mjs, settings.js, respond.js)
 *   ops.c       the transport's ops, direct or bridge, behind one call each (transport.js)
 *   routes.c    every /api/anki route, the page's files and the clip route
 *   install.c   install.js, the file half in C and the collection half on the core
 *   starter.c   starterDeck.js, with the phrases of starter_phrases.c
 *   starter_audio.c  `amgi starter-audio`, the dev command that records the starter clips
 *   gate.c      lib/rateGate.js, the one rate gate of the process
 *   gemini*.c   the Gemini client (gemini.ts, geminiWire.ts, geminiSpeech.ts) on cbase's gRPC
 *   progress.c  the step each card being made is at (GET /progress)
 *   fill.c      Fill missing audio: which notes of a deck lack the clip of their text, and the clip of one note
 *   detect.c    the languages of a deck with no stored pair, read from its notes and one Gemini request
 *   cards.c     the card generation flow (cardGeneration.ts, cardPrompts.ts, cardText.ts, sideOrder.js,
 *               audio.js, cardText.js)
 *
 * Every string a person reads has one owner here (messages.h). The JavaScript named in each file's
 * header is what it was ported from, removed at L4. */
#ifndef AMGI_APP_H
#define AMGI_APP_H
#include <stddef.h>
#include <stdint.h>

#include "../collection/bridge.h"
#include "../collection/collection.h"
#include "../collection/util.h"
#include "net/http.h"
#include "wire.h"

/* ---- web.c ---- */
/* What a request's five X-Amgi-* headers say (settings.js): each percent-decoded, a malformed escape
 * read as empty. */
typedef struct {
    str base_dir_override, collection_path, profile_name, bridge_url, bridge_token;
} amgi_settings;
void amgi_read_settings(arena *a, const cb_http_req *req, amgi_settings *out);
col_settings amgi_col_settings(const amgi_settings *s);

/* decodeURIComponent: 1 and *out, or 0 when it would throw (a bad escape, bytes that are not UTF-8). */
int amgi_uri_decode(arena *a, str raw, str *out);
/* URLSearchParams.get: 1 and the first value (decoded as the WHATWG URL parser does), or 0 for none. */
int amgi_query_get(arena *a, const char *query, const char *key, str *out);
/* JavaScript's Number(string). */
double amgi_js_number(str s);
/* A matched route's path parameter, raw (as the path spells it). */
str amgi_param(const cb_http_req *req, const char *name);

/* The answers. Every API answer carries Cache-Control: no-store, as serve.mjs's send does. */
void amgi_send_text(cb_http_res *res, int status, str text);
void amgi_send_wire(arena *a, cb_http_res *res, int status, uint32_t kind, const void *msg);
/* An error-kind answer: mode is a transport mode name or NULL. */
typedef struct {
    const char *mode;
    str error;
    int has_retry;          /* retryAfterMs and maxWaitMs, and a Retry-After header */
    uint32_t retry_after_ms;
    int not_started, daily_cap;
} amgi_error;
void amgi_send_error(arena *a, cb_http_res *res, int status, const amgi_error *e);
void amgi_send_message(arena *a, cb_http_res *res, int status, str message); /* {error: message} */
/* respond.js notReadyResponse: 409 with the mode and its sentence. */
void amgi_not_ready(arena *a, cb_http_res *res, const char *mode);

/* JS number -> wire u32, as wire_node.c's to_u32 writes one. */
uint32_t amgi_u32(double v);
wire_str amgi_ws(str s);
str amgi_str(wire_str w);

/* ---- ops.c: transport.js's ops ---- */
typedef struct {
    const col_transport *t;
    str path; /* the collection file, for the direct transport */
} amgi_ops;
int ops_is_direct(const amgi_ops *o);
int ops_list_decks(arena *a, const amgi_ops *o, col_deck **out, size_t *n, col_err *e);
int ops_list_notetypes(arena *a, const amgi_ops *o, col_notetype **out, size_t *n, col_err *e);
int ops_list_notes(arena *a, const amgi_ops *o, double deck, double offset, double limit, col_page *out, col_err *e);
int ops_field_values(arena *a, const amgi_ops *o, double deck, double nt, double field, str **out, size_t *n, col_err *e);
int ops_create_deck(arena *a, const amgi_ops *o, str name, col_deck_made *out, col_err *e);
int ops_rename_deck(arena *a, const amgi_ops *o, double deck, str name, int64_t *id, str *out_name, col_err *e);
/* Why a deck's pair is refused (both codes must be the language table's, and differ), as the one sentence the route answers 400
 * with and the command line says before it makes anything; empty when the pair is fine. */
str amgi_languages_refusal(arena *a, str known, str learning);
/* The sentences about a deck's pair, each with this one owner: the routes answer with them and the command line says them. */
str amgi_pair_names(arena *a, str known, str learning);                 /* "English -> Korean" */
str amgi_no_languages_refusal(void);                                    /* a deck with no stored pair: choose them first */
str amgi_language_mismatch_refusal(arena *a, str known, str learning, str language); /* a card in another language than the deck's */
const col_deck *amgi_find_deck(const col_deck *decks, size_t n, int64_t id);         /* the deck with this id in a list, or NULL */
int ops_set_deck_languages(arena *a, const amgi_ops *o, double deck, str known, str learning, col_deck_languages *out, col_err *e);
int ops_removal_summary(arena *a, const amgi_ops *o, double deck, col_removal *out, col_err *e);
int ops_remove_deck(arena *a, const amgi_ops *o, double deck, col_removal *out, col_err *e);
int ops_add_note(arena *a, const amgi_ops *o, const col_new_note *note, col_added *out, col_err *e);
int ops_add_notes(arena *a, const amgi_ops *o, const col_new_note *notes, size_t n, col_added **out, size_t *nout,
                  col_err *e);
/* has_note_id: the transport named the note (the bridge does); else the route's own id stands. */
int ops_update_note(arena *a, const amgi_ops *o, double note, const str *fields, size_t nfields, int has_language,
                    str language, int has_lfi, double lfi, int *has_note_id, int64_t *note_id, int *has_warning,
                    str *warning, col_err *e);
int ops_get_note(arena *a, const amgi_ops *o, double note, col_note *out, col_err *e);
int ops_remove_note(arena *a, const amgi_ops *o, double note, int64_t *note_id, col_err *e);
int ops_has_media(arena *a, const amgi_ops *o, str name, int *out, col_err *e);
int ops_has_media_many(arena *a, const amgi_ops *o, const str *names, size_t n, int *out, col_err *e);
int ops_read_media(arena *a, const amgi_ops *o, str name, int *found, str *bytes, col_err *e);
int ops_add_media(arena *a, const amgi_ops *o, str name, const void *data, size_t len, str *stored, col_err *e);

/* ---- the repository's root: where the add-ons, the card type, the starter deck and the page's files
 * are read from. The working directory, as install.js's repoRoot() and serve.mjs's start agree on
 * (the drives and the parity suite start the server there). ---- */
str amgi_root(arena *a);

/* ---- install.c ---- */
void amgi_install_get(arena *a, const amgi_settings *s, cb_http_res *res);
void amgi_install_post(arena *a, const amgi_settings *s, str body_override, cb_http_res *res);
/* The collection half on its own, for the collection runner (collection_cli): collectionDrift (1 when
 * checked, and what is stale), and installNotetypeDirect (1 when the note type is there now; *made
 * says what the core answered). */
int amgi_collection_drift(arena *a, const amgi_ops *o, str root, str **stale, size_t *n);
int amgi_install_notetype(arena *a, const amgi_ops *o, str root, col_notetype_made *made);
/* Where the profiles are (transport.js discoverProfiles). */
str amgi_base_dir(arena *a, str override);

/* ---- starter.c, starter_phrases.c ---- */
/* The starter deck's phrases: one row per language, in the language table's order, the same ten concepts in every row. */
#define STARTER_NPHRASES 10
typedef struct { const char *code; const char *phrases[STARTER_NPHRASES]; } amgi_starter_row;
extern const amgi_starter_row AMGI_STARTER_PHRASES[];
extern const size_t AMGI_NSTARTER_LANGUAGES;
void amgi_starter_get(arena *a, cb_http_res *res);
/* buildStarterDeck: 0 and the answer, or -1 with *message (a 400). */
typedef struct { int64_t deck_id; str deck_name; uint32_t added, already_there; } amgi_starter_built;
int amgi_starter_build(arena *a, const amgi_ops *o, str known, str learning, str deck_name, amgi_starter_built *out,
                       str *message);
/* Where each of the amgi note type's fields sits in a note type, by name (-1 when it has none). */
typedef struct { int cue, cue_audio, target, target_audio, target_language, cue_language, notes; } amgi_fields;
amgi_fields amgi_field_indexes(arena *a, const col_notetype *nt);

/* ---- starter_audio.c: `amgi starter-audio` ---- */
/* The command, run from the amgi binary with its argv (argv[1] is "starter-audio"); root is the repository's root. Exits 0 done,
 * 1 a clip is missing (--check), ffmpeg is missing or fails, or a file cannot be written, 4 usage, 5 Gemini (no key, the
 * daily cap, a clip that did not validate). */
int amgi_starter_audio(int argc, char **argv, const char *root);

/* ---- gen.c: POST /card-text and POST /audio ---- */
void amgi_card_text(arena *a, const amgi_ops *o, const char *mode, const wire_q_card_text *q, cb_http_res *res);
void amgi_audio(arena *a, const amgi_ops *o, const char *mode, const wire_q_audio *q, cb_http_res *res);
void amgi_progress(arena *a, cb_http_res *res); /* GET /progress: the cards being made now */
/* The Gemini channel and the gate: opened at serve_open, closed at serve_close. */
int amgi_gen_open(char *err, size_t cap);
void amgi_gen_close(void);
int amgi_generation_available(void); /* Boolean(process.env.GEMINI_API_KEY) */

/* One clip, stored: the file's name, the reference to put in a field, and whether it was there already (no Gemini call). */
typedef struct { str filename, reference; int reused; } amgi_clip;
/* The clip of text in language (named by its content), reused from the media folder unless fresh, else recorded and added as media: 0,
 * or -1 having answered (a missing key, Gemini's limits as 429, another failure as 500). Runs on the request's thread, behind the one
 * rate gate. */
int amgi_store_clip(arena *a, const amgi_ops *o, str text, str language, int fresh, amgi_clip *out, cb_http_res *res);
/* Gemini's per-minute limit is reached: 1 having answered 429 (not started, with the wait), else 0. */
int amgi_admission_refused(arena *a, cb_http_res *res);

/* ---- fill.c: POST /decks/:id/audio-plan and POST /notes/:id/audio-fill ---- */
void amgi_fill_plan(arena *a, const amgi_ops *o, const char *mode, double deck_id, const wire_q_fill *q, cb_http_res *res);
void amgi_fill_note(arena *a, const amgi_ops *o, const char *mode, double note_id, const wire_q_fill *q, cb_http_res *res);

/* ---- detect.c: POST /decks/:id/languages/detect ---- */
void amgi_deck_languages_detect(arena *a, const amgi_ops *o, const char *mode, double deck_id, cb_http_res *res);

/* ---- media names (lib/audio-store.js) and the reference a field holds (deck.js) ---- */
str amgi_media_name(arena *a, str text, str language, const char *extension);
str amgi_audio_reference(arena *a, str filename);

#endif
