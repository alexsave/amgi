/* amgi's Anki collection core in C: the port of lib/collection and of the direct
 * transport over it (src/server/anki/directClient.js), for a server that runs it on several
 * threads in one process.
 *
 * One function per directClient op, each taking the collection's path. As in Node, state lives in
 * the process and nowhere else:
 *   - every call on a path runs under that path's lock (directClient's promise chain, keyed by the
 *     path as path.resolve spells it), so two calls of this process never hold the file at once and
 *     "locked" only ever means another process (Anki) has it;
 *   - the backup ledger (backup.js) is per process, keyed the same way: a backup before the first
 *     change of a session, after anybody else changed the file, or past 30 minutes.
 * Each call opens its own connection, does one unit of work and closes it (as the Node core's
 * open.js did), so the file is never held between calls.
 *
 * Every result is allocated in the caller's arena. A call answers 0, or -1 with *err set: a
 * collection that is not ready ("locked", "not-found", "unsupported-schema", with the message
 * "collection is <state>"), or an error carrying its message and, where the route answers with
 * one, an HTTP status (404 for a deck that is not there, 400 for the Default deck). The messages
 * are the Node code's, word for word.
 *
 * Ids that arrive from a URL are doubles, as JavaScript's Number() makes them, so a NaN or a
 * fraction behaves (and is named in a message) as it did. */
#ifndef AMGI_COLLECTION_H
#define AMGI_COLLECTION_H
#include <stddef.h>
#include <stdint.h>

#include "util.h"

typedef struct {
    const char *kind; /* "locked", "not-found", "unsupported-schema", or NULL for an error */
    int status;       /* an HTTP status the error carries (404, 400), or 0 */
    str message;
} col_err;

typedef struct { const char *status; int schema; } col_state; /* status "ok" (schema set), "locked", ... */
/* known and learning: the deck's stored language pair (lang.h's codes), both empty when it has none (or
 * what it holds is not two known codes). notes: how many notes have a card in the deck or a subdeck of it. */
typedef struct { int64_t id; str name, known, learning; int64_t notes; } col_deck;
typedef struct { int64_t ord; str name, question, answer; } col_template;
typedef struct {
    int64_t id;
    str name;
    int cloze;
    int64_t sort_field;
    str *fields;
    size_t nfields;
    col_template *templates;
    size_t ntemplates;
} col_notetype;
typedef struct { int64_t id, notetype_id; str *fields; size_t nfields; str *tags; size_t ntags; } col_note;
typedef struct { col_note *notes; size_t n; double offset, limit; int has_more; } col_page;

/* A note to add (q_note): language and the learning field index are optional (has_*). */
typedef struct {
    double deck_id, notetype_id;
    str *fields;
    size_t nfields;
    str *tags;
    size_t ntags;
    int has_language;
    str language;
    int has_learning_field;
    double learning_field;
    str guid; /* the asker's (wire_q_note's guid), or empty for one the collection makes */
} col_new_note;
typedef struct {
    int ok;     /* addNotesBulk: this note went in; else error says why */
    str error;
    int64_t note_id;
    str guid;
    int64_t *card_ids;
    size_t ncards;
    int has_warning;
    str warning;
} col_added;

typedef struct { int64_t id; str name; int created; } col_deck_made;
typedef struct { int64_t id; str name; int64_t children; } col_renamed;
typedef struct { int64_t id; str known, learning; } col_deck_languages;
typedef struct { int64_t id; str name; int64_t subdecks, decks, cards, notes; } col_removal; /* subdecks: summary; decks: removal */

typedef struct { str name, front, back; } col_spec_template;
typedef struct { int64_t ord; str kind; int64_t *fields; size_t nfields; } col_requirement;
typedef struct { str name; const void *data; size_t len; } col_media;
typedef struct {
    str name;
    str *fields;
    size_t nfields;
    col_spec_template *templates;
    size_t ntemplates;
    str css;
    col_requirement *reqs;
    size_t nreqs;
} col_spec;
typedef struct { int created; int has_id; int64_t notetype_id; str reason; } col_notetype_made;

int col_status(arena *a, str path, col_state *out, col_err *err);
int col_list_decks(arena *a, str path, col_deck **out, size_t *n, col_err *err);
int col_list_notetypes(arena *a, str path, col_notetype **out, size_t *n, col_err *err);
int col_list_notes(arena *a, str path, double deck, double offset, double limit, col_page *out, col_err *err);
/* One note by id; a note that is not there is status 404 in err. */
int col_get_note(arena *a, str path, double note, col_note *out, col_err *err);
int col_count_notes(arena *a, str path, double deck, int64_t *out, col_err *err);
int col_field_values(arena *a, str path, double deck, double notetype, double field, str **out, size_t *n, col_err *err);
int col_create_notetype(arena *a, str path, const col_spec *spec, const col_media *media, size_t nmedia,
                        col_notetype_made *out, col_err *err);
int col_create_deck(arena *a, str path, str name, col_deck_made *out, col_err *err);
int col_add_note(arena *a, str path, const col_new_note *note, col_added *out, col_err *err);
int col_add_notes(arena *a, str path, const col_new_note *notes, size_t n, col_added *out, col_err *err);
int col_rename_deck(arena *a, str path, double deck, str name, col_renamed *out, col_err *err);
/* The deck's pair, in Anki's own add-on area of the deck (decks.c says where); a deck that is not there is
 * status 404 in err. The codes are the caller's to have checked. */
int col_set_deck_languages(arena *a, str path, double deck, str known, str learning, col_deck_languages *out, col_err *err);
int col_removal_summary(arena *a, str path, double deck, col_removal *out, col_err *err);
int col_remove_deck(arena *a, str path, double deck, col_removal *out, col_err *err);
int col_remove_note(arena *a, str path, double note, int64_t *note_id, int64_t *cards_removed, col_err *err);
int col_update_note(arena *a, str path, double note, const str *fields, size_t nfields, int has_language, str language,
                    int has_learning_field, double learning_field, int *has_warning, str *warning, col_err *err);
int col_has_media(arena *a, str path, str name, int *out, col_err *err);
/* col_has_media for many names under one lock: out[i] for names[i]. */
int col_has_media_many(arena *a, str path, const str *names, size_t n, int *out, col_err *err);
int col_read_media(arena *a, str path, str name, int *found, str *bytes, col_err *err);
int col_add_media(arena *a, str path, str name, const void *data, size_t len, str *stored, col_err *err);
/* The file a server sends for media `name` of the collection at `path` (cbase's cb_send_file),
 * under the one rule hasMedia and readMedia share: a separator, a NUL, ".", ".." or nothing is not a
 * media file; a symlink is not followed; only a regular file of at most 256 MiB counts. 0 and
 * *found = 1 with *file a NUL-terminated path in `a`; 0 and *found = 0 when there is no such media
 * file; -1 with err on failure. Media is written to a temporary and renamed into place, so the file
 * at a name is always whole and no lock is needed to read it. */
int col_media_path(arena *a, str path, str name, int *found, str *file, col_err *err);

/* ---- text.c: the clips a field holds and the text it is read aloud as (Fill missing audio) ---- */
/* A reference to a clip in a field, in either form Anki plays: [sound:name] (html 0) or <audio src="name"></audio> (html 1). index
 * and length are the bytes it takes in the field. */
typedef struct { str name; int html; size_t index, length; } col_audio_ref;
/* The text a field is read aloud as: its markup, comments and [sound:] gone, entities decoded, whitespace collapsed. */
str col_spoken_text(arena *a, str html);
/* Every clip the field points at, in the order they stand in it. */
size_t col_audio_references(arena *a, str field, col_audio_ref **out);
str col_audio_reference(arena *a, str filename, int html);
/* Whether amgi named the clip (AMGI_MEDIA_PREFIX, 20 hex of its hash, Anki's "-<40 hex>" clash form, mp3 or wav; or one of the
 * older scripts' "_gpt4o.mp3"). */
int col_is_owned_media_name(str name);
/* The field with the clips amgi owns replaced by one reference to *filename in the form asked (the first stays in place, the other
 * owned ones go; what is not amgi's, an image, someone's own recording, plain text, is untouched), or with them removed when filename
 * is NULL. */
str col_set_owned_audio(arena *a, str field, const str *filename, int html);

/* paths.js: the default Anki folder for this platform, and the profiles in a folder (sorted as
 * localeCompare sorts). */
str col_default_base_dir(arena *a);
typedef struct { str name, collection_path; } col_profile;
col_profile *col_list_profiles(arena *a, str base_dir, size_t *n);
#endif
