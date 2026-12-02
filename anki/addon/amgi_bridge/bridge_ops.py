# The collection operations the HTTP bridge exposes, expressed purely in
# terms of anki.collection.Collection - no aqt, no HTTP, no threading.
#
# This is the in-process mirror of server/collection/direct.c (was server/collection/index.js)'s
# Collection class: same capabilities (status, list decks, list note types,
# list notes in a deck paginated, create a deck with `::` nesting, add a
# note, update a note's fields, add a media file), same vocabulary in the
# JSON shapes each function returns, so bridge_server.py's HTTP responses and
# the C collection core's direct-file responses can be treated as interchangeable by
# whatever picks a transport on the UI side.
#
# The one rule every function here follows, and the whole reason this file
# is short: never compute anything Anki's own Collection already computes.
# server/collection/ hand-rolls usn, mod, sfld and csum because it is
# talking to a *closed* collection file with nothing else to do the
# bookkeeping. In-process, `col` already has the pen - `col.decks.id`,
# `col.add_note`, `col.update_note`, `col.media.write_data` - so every
# mutation here is a call into Anki's API, never a raw SQL write.
#
# No function in this file touches aqt.operations, mw, or a socket. It is
# tested (tests/anki/addon/test_bridge_ops.py, against a real
# anki.collection.Collection): only bridge_dispatch.py knows this file
# exists inside an Anki add-on at all.

from __future__ import annotations

import os

import dataclasses
from typing import TYPE_CHECKING, Any, Optional, Sequence

try:
    # The normal case: Anki has amgi_bridge's parent directory on sys.path and
    # imports this as part of the amgi_bridge package.
    from .deck_text import looks_romanized
except ImportError:
    # tests/anki/addon/ imports this module directly, with the add-on's own directory on
    # sys.path (see tests/anki/addon/test_bridge_ops.py) - the same dual-import tolerance
    # the add-on's own modules use for each other.
    from deck_text import looks_romanized

if TYPE_CHECKING:
    from anki.collection import Collection, OpChanges


@dataclasses.dataclass(frozen=True)
class OpResult:
    """What a mutating function in this file returns: the JSON-ready payload
    for the HTTP response, plus the real `OpChanges` Anki's own API handed
    back for that mutation. bridge_dispatch.py's CollectionOp reads `.changes`
    off this (see aqt.operations.HasChangesProperty) to fire Anki's own
    change hooks - the browser, deck list and editor all noticing a note or
    deck the bridge just added - exactly as if the write had come from
    Anki's UI instead of an HTTP request.
    """

    payload: Any
    changes: "OpChanges"


def status(col: Optional["Collection"], *, profile_name: Optional[str], anki_version: str, qt_version: str) -> dict:
    """Collection/profile/version status. Unlike every other function here,
    this one is meaningful with `col is None` (no profile open yet, or the
    profile picker is showing) - the whole point of a status endpoint is to
    answer "is there anything to talk to" without demanding there is."""
    if col is None:
        return {
            "profileOpen": profile_name is not None,
            "profileName": profile_name,
            "collectionOpen": False,
            "schemaVersion": None,
            "ankiVersion": anki_version,
            "qtVersion": qt_version,
        }
    return {
        "profileOpen": True,
        "profileName": profile_name,
        "collectionOpen": True,
        "schemaVersion": col.db.scalar("select ver from col"),
        "ankiVersion": anki_version,
        "qtVersion": qt_version,
    }


def list_decks(col: "Collection") -> list[dict]:
    # include_filtered=True (the default): server/collection/decks.c's
    # listDecks is a plain, unfiltered `SELECT id, name FROM decks`, and this
    # matches it rather than diverging to hide filtered decks.
    #
    # Each deck's language pair rides along: it is one key of the deck's own add-on area (LANGUAGES_KEY),
    # which `all_names_and_ids` does not carry, so the legacy dicts come in one `col.decks.all()` call and
    # are looked up by id (the names keep their order). A value that is not two words reads as no pair
    # (""); the server checks the codes themselves.
    #
    # Each deck's note count rides along too (list_notes_in_deck's total: the notes with a card in the deck
    # or a subdeck), all of them from one read of the cards, so the deck list is one request.
    pairs = {int(d["id"]): _pair_of(d) for d in col.decks.all()}
    decks = col.decks.all_names_and_ids()
    up: dict = {}
    for d in decks:
        for child in col.decks.deck_and_child_ids(d.id):
            up.setdefault(int(child), []).append(d.id)
    notes: dict = {}
    for _nid, deck_ids in _note_decks(col):
        for counted in {deck for did in deck_ids for deck in up.get(did, ())}:
            notes[counted] = notes.get(counted, 0) + 1
    return [
        {"id": d.id, "name": d.name, "known": pairs.get(d.id, ("", ""))[0], "learning": pairs.get(d.id, ("", ""))[1],
         "notes": notes.get(d.id, 0)}
        for d in decks
    ]


def _note_decks(col: "Collection"):
    """Each note with a card, and the decks its cards are in: (note id, [deck id, ...]), by note id."""
    nid, dids = None, []
    for row_nid, did in col.db.execute(
        "select distinct c.nid, c.did from cards c join notes n on n.id = c.nid order by c.nid"
    ):
        if row_nid != nid:
            if nid is not None:
                yield nid, dids
            nid, dids = row_nid, []
        dids.append(int(did))
    if nid is not None:
        yield nid, dids


# The deck's own add-on area is where Anki keeps every key it does not know, and what an add-on writes with
# `deck[key] = ...; col.decks.save(deck)`. amgi's pair is this key, one string "<known> <learning>" ("en zh_cn"):
# server/collection/decks.c writes the same when Anki is closed.
LANGUAGES_KEY = "amgiLanguages"


def _pair_of(deck: dict) -> tuple:
    """The two halves of the stored string, or ("", "") when it is not exactly two words split by one space."""
    value = deck.get(LANGUAGES_KEY)
    if isinstance(value, str):
        parts = value.split(" ")
        if len(parts) == 2 and parts[0] and parts[1]:
            return parts[0], parts[1]
    return "", ""


def set_deck_languages(col: "Collection", deck_id: int, known: str, learning: str) -> OpResult:
    """Store the deck's language pair in the deck, through Anki's own API (`col.decks.update_dict`, which `save`
    calls for a deck dict but which, unlike `save`, hands back the OpChanges a CollectionOp needs; it is what
    keeps the deck's mtime, usn and the collection's mod right for sync). The codes are the server's to have
    checked. A deck that is not there is DeckNotFound, 404."""
    deck = col.decks.get(int(deck_id), default=False)
    if deck is None:
        raise DeckNotFound(f"no deck with id {deck_id} in this collection")
    deck[LANGUAGES_KEY] = f"{known} {learning}"
    changes = col.decks.update_dict(deck)
    return OpResult(payload={"id": int(deck_id), "known": known, "learning": learning}, changes=changes)


def list_notetypes(col: "Collection") -> list[dict]:
    result = []
    for name_id in col.models.all_names_and_ids():
        notetype = col.models.get(name_id.id)
        if notetype is None:
            continue
        result.append(
            {
                "id": notetype["id"],
                "name": notetype["name"],
                "kind": "cloze" if notetype["type"] == 1 else "normal",
                "sortFieldIndex": notetype["sortf"],
                "fieldNames": [f["name"] for f in notetype["flds"]],
                "templates": [
                    # answerFormat matters as much as questionFormat and was
                    # missing: it is half of what "is this card design current"
                    # means, and a change that only touches the back template
                    # was invisible to every caller (see
                    # server/amgi/install.c's collectionDrift).
                    {"ord": t["ord"], "name": t["name"], "questionFormat": t["qfmt"], "answerFormat": t["afmt"]}
                    for t in notetype["tmpls"]
                ],
            }
        )
    return result


def list_notes_in_deck(col: "Collection", deck_id: int, *, offset: int = 0, limit: int = 200) -> dict:
    """Notes with at least one card in `deck_id` or a subdeck of it, oldest
    id first, paginated at the SQL layer (LIMIT/OFFSET on an indexed join)
    so a 20k-note deck costs one small query per page, not one big load: the
    same shape server/collection/notes.c's listNotesInDeck uses,
    reusing Anki's own `col.db` rather than a second SQLite connection.

    Field/tag splitting is left to `col.get_note()` (real Note objects, one
    per row of *this page only*) instead of hand-parsing `flds` - the pure
    read-side equivalent of "let Anki's API do the bookkeeping".
    """
    deck_ids = tuple(col.decks.deck_and_child_ids(deck_id))
    if not deck_ids:
        return {"notes": [], "total": 0, "offset": offset, "limit": limit}

    placeholders = ",".join("?" for _ in deck_ids)
    total = col.db.scalar(
        f"SELECT COUNT(DISTINCT n.id) FROM notes n JOIN cards c ON c.nid = n.id WHERE c.did IN ({placeholders})",
        *deck_ids,
    )
    note_ids = col.db.list(
        f"SELECT DISTINCT n.id FROM notes n JOIN cards c ON c.nid = n.id "
        f"WHERE c.did IN ({placeholders}) ORDER BY n.id LIMIT ? OFFSET ?",
        *deck_ids,
        limit,
        offset,
    )
    notes = []
    for note_id in note_ids:
        note = col.get_note(note_id)
        notes.append(
            {
                "id": note.id,
                "notetypeId": note.mid,
                "fields": list(note.fields),
                "tags": list(note.tags),
            }
        )
    return {"notes": notes, "total": total, "offset": offset, "limit": limit}


def list_field_values(col: "Collection", deck_id: int, notetype_id: int, field_index: int) -> list[str]:
    """One field's value across every note of `notetype_id` already in
    `deck_id` - what the web UI's bulk-add-from-paste screen checks a pasted
    line against before writing it, so pasting the same song twice doesn't
    produce a second set of notes.

    Deliberately a raw `flds` split rather than `col.get_note()` per row (the
    way list_notes_in_deck reads a page of notes): a bulk paste needs every
    matching note's text at once to dedupe against, not one page, and a
    Note object's extra bookkeeping (tags, note type lookup) is wasted work
    when all that's wanted is one field's string. Same WHERE clause as
    list_notes_in_deck (did = ?, no subdeck expansion) plus the note-type
    filter, so this only ever compares against the note type bulk add is
    about to write into.
    """
    deck_ids = tuple(col.decks.deck_and_child_ids(deck_id))
    if not deck_ids:
        return []
    placeholders = ",".join("?" for _ in deck_ids)
    rows = col.db.all(
        f"SELECT DISTINCT n.id, n.flds FROM notes n JOIN cards c ON c.nid = n.id "
        f"WHERE c.did IN ({placeholders}) AND n.mid = ?",
        *deck_ids,
        notetype_id,
    )
    values = []
    for _note_id, flds in rows:
        fields = flds.split("\x1f")
        values.append(fields[field_index] if 0 <= field_index < len(fields) else "")
    return values


def has_media(col: "Collection", filename: str) -> bool:
    """Whether a content-hashed clip name (amgi_media_name in the server) is
    already in this collection's media folder, so the web UI's bulk-add screen
    can skip a generation call it would only throw away.
    """
    return col.media.have(filename)


def media_present(col: "Collection", names: Sequence[str]) -> list:
    """The names, of those given, that has_media finds, in the order given."""
    return [name for name in names if has_media(col, name)]


def add_notes_bulk(col: "Collection", notes: Sequence[dict]) -> OpResult:
    """Add several notes in one call, so the bridge dispatcher (see
    bridge_dispatch.add_notes_bulk) can wrap the whole batch in a single
    `CollectionOp` - one undo step and one round of Anki's own change hooks
    firing, instead of one of each per note. A bulk paste of 60 lines through
    60 separate `POST /notes` calls would each open and close their own
    CollectionOp on Anki's main thread, which is slow and (worse) repaints
    the browser/deck list 60 times in a row for what the user experiences as
    a single action.

    Each note is validated and added independently; one bad note (wrong field
    count, unknown note type) is reported in its own result slot rather than
    aborting notes already added earlier in the same batch - a paste is a
    batch of independent lines, not a single transaction that should all
    fail together over one bad line.

    `changes` on the returned OpResult is whichever successful add's own
    OpChanges was seen last, not a real union of all of them - every
    successful call in this loop sets the same flags (a note and its cards
    were added), so any one of them is equally correct as the signal
    CollectionOp forwards to Anki's change hooks. An empty, real OpChanges is
    used when nothing was actually added, the same convention create_deck
    above uses for its own no-op case.
    """
    results = []
    changes: Optional["OpChanges"] = None
    for note in notes:
        try:
            op_result = add_note(
                col,
                deck_id=note["deck_id"],
                notetype_id=note["notetype_id"],
                fields=note["fields"],
                tags=note.get("tags", ()),
                language=note.get("language"),
                learning_field_index=note.get("learning_field_index"),
                guid=note.get("guid"),
            )
            results.append({"ok": True, **op_result.payload})
            # A note found already there (its guid, a write sent again) changed nothing: its empty
            # OpChanges never stands in for a real add's.
            if changes is None or op_result.changes.note:
                changes = op_result.changes
        except Exception as error:  # noqa: BLE001 - reported per note, batch continues
            results.append({"ok": False, "error": str(error)})

    if changes is None:
        from anki.collection import OpChanges

        changes = OpChanges()
    return OpResult(payload={"results": results}, changes=changes)


def create_deck(col: "Collection", human_name: str) -> OpResult:
    """Find-or-create `human_name`, creating any missing `::` ancestors,
    the same contract as Anki's own "Create Deck" dialog and as
    server/collection/decks.c's resolveOrCreateDeck: a name that
    already exists (matched with Anki's real collation, not an ASCII
    approximation of it - see decks.js's own module comment for the gap this
    closes) is returned rather than duplicated.

    `col.decks.id(name)` already walks the "::" ancestors and does this
    matching internally, but its return value is a bare id: the
    `OpChangesWithId` the backend actually produced for a newly-created deck
    is thrown away by that convenience wrapper. Recreating the ancestor walk
    here with `id_for_name` (a plain read) and `add_deck_legacy` (Anki's own
    mutating primitive) only decides *which* backend calls to make; every
    byte written - id allocation, usn, mod, the unicase-collated name index -
    is still Anki's own, never re-derived here.
    """
    components = human_name.split("::")
    changes: Optional["OpChanges"] = None
    created_any = False

    for depth in range(1, len(components) + 1):
        prefix = "::".join(components[:depth])
        if col.decks.id_for_name(prefix) is not None:
            continue
        deck = col.decks.new_deck_legacy(False)
        deck["name"] = prefix
        changes = col.decks.add_deck_legacy(deck).changes
        created_any = True

    final_id = col.decks.id_for_name(human_name)
    if final_id is None:
        # Anki normalizes component whitespace/blank components the same way
        # name.rs does (see decks.js's normalizeComponent for the reasoning
        # this mirrors); id_for_name on the raw, un-normalized human_name can
        # miss for the same reason. col.decks.id() applies that
        # normalization and is the fallback of record here.
        final_id = col.decks.id(human_name)
        if changes is None:
            created_any = True
    deck = col.decks.get(final_id)
    payload = {"deck": {"id": final_id, "name": deck["name"]}, "created": created_any}
    if changes is None:
        # Nothing was actually created (every ancestor already existed): a
        # real but empty OpChanges, so callers can still treat this
        # uniformly as "an OpResult with real changes attached".
        from anki.collection import OpChanges

        changes = OpChanges()
    return OpResult(payload=payload, changes=changes)


def _romanization_warning(
    field_names: Sequence[str], fields: Sequence[str], language: Optional[str], learning_field_index: Optional[int]
) -> Optional[str]:
    """Port of server/collection/notes.c's romanizationWarning - see
    cardText.ts's looksRomanized (mirrored here by deck_text.looks_romanized)
    for the policy. Both `language` and `learning_field_index` are optional
    and caller-supplied (a bridge client typing a note by hand can send
    neither, and nothing is checked); only the ONE field the caller names is
    ever looked at, never every field, so a note's known-language side being
    ordinary English is never mistaken for the bug this exists to catch.
    """
    if not language or learning_field_index is None:
        return None
    if not (0 <= learning_field_index < len(fields)):
        return None
    text = fields[learning_field_index]
    if not looks_romanized(text, language):
        return None
    name = field_names[learning_field_index] if learning_field_index < len(field_names) else f"field {learning_field_index}"
    return f'"{name}" looks fully romanised for a {language} note - check it is not meant to be written in {language}\'s own script.'


def add_note(
    col: "Collection",
    *,
    deck_id: int,
    notetype_id: int,
    fields: Sequence[str],
    tags: Sequence[str] = (),
    language: Optional[str] = None,
    learning_field_index: Optional[int] = None,
    guid: Optional[str] = None,
) -> OpResult:
    """Add a note to `deck_id`, letting Anki generate whatever cards its note
    type's templates (or cloze numbers) call for - `col.add_note` does that
    itself; this function's only job is validating the field count against
    the note type first, so a mismatch is a clear error instead of Anki
    silently padding or truncating.

    `language`/`learning_field_index` are optional and only feed the
    romanisation guard (see _romanization_warning) - omitting either just
    means nothing is checked, same as before this guard existed.

    `guid` is the asker's, so a write sent again (amgi's server retrying a
    bulk write whose answer came after its 30 seconds, while this one's
    CollectionOp went on and committed) adds nothing twice: a note already
    under that guid with this note type and these fields is this write's,
    answered as added, with no change made. A guid on any other note is a
    stranger's draw, and the new note keeps the one Anki gives it, as the
    server's own writer does (server/collection/notes.c).
    """
    notetype = col.models.get(notetype_id)
    if notetype is None:
        raise ValueError(f"no note type with id {notetype_id} in this collection")
    field_names = col.models.field_names(notetype)
    if len(fields) != len(field_names):
        raise ValueError(f'note type "{notetype["name"]}" has {len(field_names)} fields, got {len(fields)}')

    warning = _romanization_warning(field_names, fields, language, learning_field_index)
    if guid:
        existing_id = col.db.scalar("select id from notes where guid = ?", guid)
        if existing_id:
            existing = col.get_note(existing_id)
            if existing.mid == notetype_id and list(existing.fields) == list(fields):
                from anki.collection import OpChanges

                payload = {"noteId": existing.id, "guid": existing.guid, "cardIds": [c.id for c in existing.cards()]}
                if warning:
                    payload["warning"] = warning
                return OpResult(payload=payload, changes=OpChanges())

    note = col.new_note(notetype)
    for index, value in enumerate(fields):
        note.fields[index] = value
    if tags:
        note.tags = list(tags)
    if guid and not col.db.scalar("select 1 from notes where guid = ?", guid):
        note.guid = guid

    # col.add_note() returns OpChangesWithCount, not a bare OpChanges (unlike
    # col.update_note() below) - its own .changes field is the real OpChanges
    # that aqt.operations.on_op_finished expects. Storing the wrapper itself
    # here used to hand deckbrowser.op_executed/browser/table/table.py an
    # object missing the study_queues/browser_table attributes they read off
    # a real OpChanges, crashing Anki's own UI-refresh hooks (AttributeError)
    # right after every successful add - the note was written correctly, only
    # the live refresh blew up.
    changes = col.add_note(note, deck_id).changes
    payload = {"noteId": note.id, "guid": note.guid, "cardIds": [c.id for c in note.cards()]}
    if warning:
        payload["warning"] = warning
    return OpResult(payload=payload, changes=changes)


def update_note(
    col: "Collection",
    note_id: int,
    fields: Sequence[str],
    language: Optional[str] = None,
    learning_field_index: Optional[int] = None,
) -> OpResult:
    """Replace a note's field contents in place. Like
    server/collection/notes.c's updateNoteFields, this never touches
    tags or regenerates cards - a card's existence was decided once, at add
    time, from the note type's templates, and changing field text doesn't
    retroactively add or remove cards in real Anki either.
    """
    note = col.get_note(note_id)
    notetype = note.note_type()
    field_names = col.models.field_names(notetype) if notetype else []
    if len(fields) != len(field_names):
        name = notetype["name"] if notetype else "<unknown>"
        raise ValueError(f'note type "{name}" has {len(field_names)} fields, got {len(fields)}')

    for index, value in enumerate(fields):
        note.fields[index] = value

    changes = col.update_note(note)
    warning = _romanization_warning(field_names, fields, language, learning_field_index)
    payload = {"noteId": note.id}
    if warning:
        payload["warning"] = warning
    return OpResult(payload=payload, changes=changes)


def rename_deck(col: "Collection", deck_id: int, human_name: str) -> OpResult:
    """Rename a deck, through Anki's own API.

    `col.decks.rename` is what handles the two things that make this more
    than a string update: a subdeck is a deck whose NAME carries its parent's
    as a prefix, so every descendant has to be rewritten too, and renaming
    INTO a subdeck needs the parent deck to exist. Doing it here means the
    Node side's hand-rolled version (server/collection/decks.c) and
    this one cannot disagree about either, because this one is the reference.

    An OpResult like every other write here: bridge_dispatch's CollectionOp
    reads `.changes` off it and hands the caller `.payload`. It used to return
    the bare dict, which the dispatcher could not unwrap, so a rename through
    a real Anki failed after the deck had already been renamed.
    """
    deck = col.decks.get(int(deck_id), default=False)
    if deck is None:
        raise DeckNotFound(f"no deck with id {deck_id} in this collection")
    changes = col.decks.rename(deck, human_name)
    renamed = col.decks.get(int(deck_id))
    payload = {"id": int(deck_id), "name": (renamed or {}).get("name", human_name).replace("\x1f", "::")}
    return OpResult(payload=payload, changes=changes)


def get_note(col: "Collection", note_id: int) -> dict:
    """One note by id, as list_notes_in_deck lists it (`col.get_note` does the
    field and tag splitting there too). A note that is not there is
    NoteNotFound, which the bridge answers 404, so a caller can tell "gone"
    from a bad request."""
    if col.db.scalar("select count() from notes where id = ?", int(note_id)) == 0:
        raise NoteNotFound(f"no note with id {note_id} in this collection")
    note = col.get_note(int(note_id))
    return {"id": note.id, "notetypeId": note.mid, "fields": list(note.fields), "tags": list(note.tags)}


def remove_note(col: "Collection", note_id: int) -> OpResult:
    """Delete one note and its cards.

    `col.remove_notes` rather than any SQL of our own: it is what writes the
    graves a sync needs so the deletion propagates instead of the note being
    pushed back from AnkiWeb, and it is undoable from Anki's own Edit menu
    afterwards, which deleting rows by hand would not be.
    """
    if col.db.scalar("select count() from notes where id = ?", int(note_id)) == 0:
        raise LookupError(f"no note with id {note_id} in this collection")
    removed = col.remove_notes([int(note_id)])
    return OpResult(payload={"noteId": int(note_id), "cardsRemoved": removed.count}, changes=removed.changes)


class DeckNotFound(LookupError):
    """A deck id the collection does not have: the bridge answers 404 for it
    (bridge_server reads `http_status`), so the app can tell "already gone"
    from a bad request."""

    http_status = 404


class NoteNotFound(LookupError):
    """A note id the collection does not have: 404, as DeckNotFound is."""

    http_status = 404


DEFAULT_DECK_ID = 1


def _removal(col: "Collection", deck_id: int) -> dict:
    """What deleting `deck_id` takes, read only, by the rule Anki's own
    remove_decks_and_child_decks follows (rslib/src/decks/remove.rs): every
    card in a normal deck of the tree, or whose home deck is one (a card
    borrowed by a filtered deck anywhere); every note left with no card; a
    filtered deck's other cards are sent home, not deleted. The same counts
    server/collection/decks.c reports for a closed collection."""
    deck = col.decks.get(int(deck_id), default=False)
    if deck is None:
        raise DeckNotFound(f"no deck with id {deck_id} in this collection")
    tree = col.decks.deck_and_child_ids(int(deck_id))
    normal = [did for did in tree if not col.decks.get(did)["dyn"]]
    ids = ",".join(str(int(did)) for did in normal)
    goes = lambda t: f"({t}.did in ({ids}) or ({t}.odid != 0 and {t}.odid in ({ids})))"  # noqa: E731
    cards = col.db.scalar(f"select count() from cards c where {goes('c')}")
    notes = col.db.scalar(
        f"select count(distinct c.nid) from cards c where {goes('c')} "
        f"and not exists (select 1 from cards o where o.nid = c.nid and not {goes('o')})"
    )
    return {
        "id": int(deck_id),
        "name": deck["name"].replace("\x1f", "::"),
        "subdecks": len(tree) - 1,
        "cards": cards,
        "notes": notes,
        "decks": len([did for did in tree if did != DEFAULT_DECK_ID]),
    }


def deck_summary(col: "Collection", deck_id: int) -> dict:
    """What the page's confirmation names before anything goes: the deck,
    how many subdecks, cards and notes deleting it takes."""
    found = _removal(col, deck_id)
    return {k: found[k] for k in ("id", "name", "subdecks", "cards", "notes")}


def remove_deck(col: "Collection", deck_id: int) -> OpResult:
    """Delete a deck and every deck under it, with their cards and the notes
    left with no card, through Anki's own `col.decks.remove`: it writes the
    graves a sync needs, sends a filtered deck's cards home, clears the
    deck's own config keys, and is one undo step in Anki's Edit menu.

    The Default deck (id 1) is refused: Anki never removes it, only empties
    it and resets its name, which is not what deleting says. The page never
    offers it either.
    """
    if int(deck_id) == DEFAULT_DECK_ID:
        raise ValueError("The Default deck cannot be deleted: Anki keeps it, and would only empty it.")
    found = _removal(col, deck_id)
    removed = col.decks.remove([int(deck_id)])
    payload = {k: found[k] for k in ("id", "name", "decks", "notes")}
    payload["cards"] = removed.count
    return OpResult(payload=payload, changes=removed.changes)


def read_media(col: "Collection", filename: str) -> Optional[bytes]:
    """The bytes of one media file, or None when it is not there.

    This exists so the web UI can play a clip back while Anki is open, which
    is the case the direct transport cannot serve at all: Anki holds
    collection.anki2 in an exclusive lock, so nothing outside this process
    can read the note that names the clip. The media FOLDER is not locked -
    it is ordinary files next to the collection - but the app still has to
    come through here, because it has no way to learn the folder's path while
    the collection it would read that from is unreadable.

    `filename` arrives from a note field, which is content anyone could have
    put in a collection, so it is refused outright if it carries a path
    separator or a parent segment rather than being normalised into
    something safe. The only legitimate values are the bare names Anki's own
    media manager produced.
    """
    if not filename or "/" in filename or "\\" in filename or "\x00" in filename:
        return None
    if filename in (".", ".."):
        return None
    folder = col.media.dir()
    full = os.path.join(folder, filename)
    # The shape check above keeps the name from walking out; a link IN the
    # folder can still point out of it (a shared deck can carry anything), so
    # the file is read only where it resolves to inside the folder, links on
    # both sides followed (the folder itself may be a link).
    if os.path.dirname(os.path.realpath(full)) != os.path.realpath(folder):
        return None
    if not os.path.isfile(full):
        return None
    with open(full, "rb") as handle:
        return handle.read()


def add_media(col: "Collection", desired_name: str, data: bytes) -> dict:
    """Write `data` into the collection's media folder under (close to)
    `desired_name`, returning the filename Anki actually used - `col.media`
    is Anki's own media manager, so the same content-hash-on-collision
    dedup server/collection/media.c re-implements for a closed
    collection happens here for free, and this function's whole job is
    reduced to "call it and hand back what it says".
    """
    filename = col.media.write_data(desired_name, data)
    return {"filename": filename}
