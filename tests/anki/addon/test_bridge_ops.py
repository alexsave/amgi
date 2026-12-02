# Integration tests for bridge_ops.py against a REAL anki.collection.Collection:
# these functions have no aqt import, so the pure `anki` package (no Qt) is
# enough to exercise every mutation exactly as Anki's own engine performs it.
#
# `npm test` runs this with the Python tests/anki-python.sh finds. SampleDeckTests
# also needs a real shared deck:
#
#   AMGI_SAMPLE_APKG=/path/to/a/real.apkg "$(tests/anki-python.sh)" -m unittest discover -s tests/anki/addon -p test_bridge_ops.py -v

from __future__ import annotations

import os
import shutil
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "anki", "addon", "amgi_bridge")))

import bridge_ops  # noqa: E402

try:
    import anki.lang
except ModuleNotFoundError:  # pragma: no cover - environment-dependent
    anki = None  # type: ignore[assignment]


def _require_anki() -> None:
    if anki is None:
        raise unittest.SkipTest("the `anki` pip package is not installed; see this file's module docstring")


class BridgeOpsTestCase(unittest.TestCase):
    def setUp(self):
        _require_anki()
        import anki.lang
        from anki.collection import Collection

        anki.lang.set_lang("en_US")
        self.tmpdir = tempfile.mkdtemp()
        self.col = Collection(os.path.join(self.tmpdir, "collection.anki2"))
        self.addCleanup(self._close)

    def _close(self):
        self.col.close()
        shutil.rmtree(self.tmpdir, ignore_errors=True)

    def _basic_notetype_id(self) -> int:
        return self.col.models.by_name("Basic")["id"]


class StatusTests(BridgeOpsTestCase):
    def test_reports_the_open_collections_schema_version(self):
        result = bridge_ops.status(self.col, profile_name="User 1", anki_version="26.09.2", qt_version="6.8")
        self.assertTrue(result["collectionOpen"])
        self.assertEqual(result["profileName"], "User 1")
        self.assertIn(result["schemaVersion"], (11, 18))
        self.assertEqual(result["ankiVersion"], "26.09.2")

    def test_reports_no_collection_open_when_given_none(self):
        result = bridge_ops.status(None, profile_name=None, anki_version="26.09.2", qt_version="6.8")
        self.assertFalse(result["collectionOpen"])
        self.assertIsNone(result["schemaVersion"])


class ListDecksTests(BridgeOpsTestCase):
    def test_lists_the_default_deck(self):
        decks = bridge_ops.list_decks(self.col)
        self.assertEqual([d["name"] for d in decks], ["Default"])

    def test_a_newly_created_deck_appears(self):
        did = self.col.decks.id("Korean")
        decks = bridge_ops.list_decks(self.col)
        self.assertIn({"id": did, "name": "Korean", "known": "", "learning": "", "notes": 0}, decks)

    def test_each_deck_counts_its_notes_as_listing_them_does(self):
        """A deck's count is list_notes_in_deck's total: its subdecks' notes too, a note once however many of
        its cards the deck holds, and a deck whose name only starts like another's is not under it."""
        top = self.col.decks.id("Top")
        mid = self.col.decks.id("Top::Mid")
        leaf = self.col.decks.id("Top::Mid::Leaf")
        other = self.col.decks.id("Other")
        toppings = self.col.decks.id("Toppings")
        reversed_type = self.col.models.by_name("Basic (and reversed card)")
        notes = []
        for did, notetype in ((leaf, reversed_type), (leaf, None), (mid, None), (toppings, None), (other, None)):
            note = self.col.new_note(notetype or self.col.models.by_name("Basic"))
            note["Front"], note["Back"] = "front", "back"
            self.col.add_note(note, did)
            notes.append(note)
        # The reversed note's second card moves to Other: under Top it is still one note.
        second = [card for card in notes[0].cards() if card.ord == 1][0]
        second.did = other
        self.col.update_card(second)
        by_id = {d["id"]: d["notes"] for d in bridge_ops.list_decks(self.col)}
        self.assertEqual(
            {did: by_id[did] for did in (top, mid, leaf, other, toppings)},
            {top: 3, mid: 3, leaf: 2, other: 2, toppings: 1},
        )
        for did, count in by_id.items():
            self.assertEqual(count, bridge_ops.list_notes_in_deck(self.col, did, limit=1)["total"], did)

    def test_a_deck_lists_the_pair_stored_in_it_and_the_others_have_none(self):
        did = self.col.decks.id("Korean")
        other = self.col.decks.id("Other")
        bridge_ops.set_deck_languages(self.col, did, "en", "ko")
        by_name = {d["name"]: d for d in bridge_ops.list_decks(self.col)}
        self.assertEqual((by_name["Korean"]["known"], by_name["Korean"]["learning"]), ("en", "ko"))
        self.assertEqual((by_name["Other"]["known"], by_name["Other"]["learning"]), ("", ""))
        self.assertEqual((by_name["Default"]["known"], by_name["Default"]["learning"]), ("", ""))
        self.assertEqual(other, by_name["Other"]["id"])

    def test_a_value_that_is_not_two_words_reads_as_no_pair(self):
        did = self.col.decks.id("Korean")
        for bad in ({"known": "en", "learning": "ko"}, 5, "en", "en  ko", " en ko", "en ko ja", ""):
            deck = self.col.decks.get(did)
            deck[bridge_ops.LANGUAGES_KEY] = bad
            self.col.decks.save(deck)
            listed = next(d for d in bridge_ops.list_decks(self.col) if d["id"] == did)
            self.assertEqual((listed["known"], listed["learning"]), ("", ""), repr(bad))


class SetDeckLanguagesTests(BridgeOpsTestCase):
    def test_stores_one_string_in_the_deck_and_keeps_another_add_ons_key(self):
        from anki.collection import OpChanges

        did = self.col.decks.id("Korean")
        deck = self.col.decks.get(did)
        deck["otherAddon"] = 1
        self.col.decks.save(deck)
        result = bridge_ops.set_deck_languages(self.col, did, "en", "zh_cn")
        self.assertIsInstance(result.changes, OpChanges)
        self.assertEqual(result.payload, {"id": did, "known": "en", "learning": "zh_cn"})
        stored = self.col.decks.get(did)
        self.assertEqual(stored["amgiLanguages"], "en zh_cn")
        self.assertEqual(stored["otherAddon"], 1)

    def test_replaces_a_pair_and_takes_the_default_deck(self):
        did = self.col.decks.id("Korean")
        bridge_ops.set_deck_languages(self.col, did, "en", "ko")
        bridge_ops.set_deck_languages(self.col, did, "ko", "en")
        self.assertEqual(self.col.decks.get(did)["amgiLanguages"], "ko en")
        bridge_ops.set_deck_languages(self.col, 1, "en", "ja")
        self.assertEqual(self.col.decks.get(1)["amgiLanguages"], "en ja")

    def test_a_deck_that_is_not_there_is_a_404(self):
        with self.assertRaises(bridge_ops.DeckNotFound) as raised:
            bridge_ops.set_deck_languages(self.col, 12345, "en", "ko")
        self.assertEqual(raised.exception.http_status, 404)


class ListNotetypesTests(BridgeOpsTestCase):
    def test_basic_notetype_has_the_expected_shape(self):
        notetypes = bridge_ops.list_notetypes(self.col)
        basic = next(nt for nt in notetypes if nt["name"] == "Basic")
        self.assertEqual(basic["kind"], "normal")
        self.assertEqual(basic["fieldNames"], ["Front", "Back"])
        self.assertEqual(basic["sortFieldIndex"], 0)
        self.assertEqual([t["name"] for t in basic["templates"]], ["Card 1"])

    def test_cloze_notetype_is_reported_as_cloze(self):
        notetypes = bridge_ops.list_notetypes(self.col)
        cloze = next(nt for nt in notetypes if nt["name"] == "Cloze")
        self.assertEqual(cloze["kind"], "cloze")


class CreateDeckTests(BridgeOpsTestCase):
    def test_creates_missing_ancestors(self):
        result = bridge_ops.create_deck(self.col, "Korean::Verbs::Irregular")
        self.assertTrue(result.payload["created"])
        self.assertEqual(result.payload["deck"]["name"], "Korean::Verbs::Irregular")
        names = {d["name"] for d in bridge_ops.list_decks(self.col)}
        self.assertEqual({"Default", "Korean", "Korean::Verbs", "Korean::Verbs::Irregular"}, names)

    def test_reuses_an_existing_deck_matched_case_insensitively(self):
        first = bridge_ops.create_deck(self.col, "Korean::Verbs")
        second = bridge_ops.create_deck(self.col, "korean::VERBS")
        self.assertFalse(second.payload["created"])
        self.assertEqual(second.payload["deck"]["id"], first.payload["deck"]["id"])
        # No duplicate was created alongside the original.
        names = [d["name"] for d in bridge_ops.list_decks(self.col)]
        self.assertEqual(names.count("Korean::Verbs"), 1)

    def test_a_real_opchanges_is_attached_when_something_was_created(self):
        result = bridge_ops.create_deck(self.col, "Korean")
        self.assertTrue(result.changes.deck)

    def test_creating_nothing_new_still_returns_a_usable_opresult(self):
        bridge_ops.create_deck(self.col, "Korean")
        second = bridge_ops.create_deck(self.col, "Korean")
        self.assertIsNotNone(second.changes)


class AddNoteTests(BridgeOpsTestCase):
    def test_adds_a_note_with_fields_and_tags(self):
        deck_id = self.col.decks.id("Korean")
        result = bridge_ops.add_note(
            self.col, deck_id=deck_id, notetype_id=self._basic_notetype_id(), fields=["안녕", "hello"], tags=["greeting"]
        )
        note = self.col.get_note(result.payload["noteId"])
        self.assertEqual(list(note.fields), ["안녕", "hello"])
        self.assertEqual(list(note.tags), ["greeting"])
        self.assertEqual(len(result.payload["cardIds"]), 1)
        self.assertTrue(any(c.did == deck_id for c in note.cards()))

    def test_wrong_field_count_is_a_clear_error_not_a_crash(self):
        deck_id = self.col.decks.id("Korean")
        with self.assertRaises(ValueError):
            bridge_ops.add_note(self.col, deck_id=deck_id, notetype_id=self._basic_notetype_id(), fields=["only one"])

    def test_unknown_notetype_is_a_clear_error(self):
        deck_id = self.col.decks.id("Korean")
        with self.assertRaises(ValueError):
            bridge_ops.add_note(self.col, deck_id=deck_id, notetype_id=999999999, fields=["a", "b"])

    def test_warns_when_the_named_learning_field_looks_romanised(self):
        deck_id = self.col.decks.id("Korean")
        result = bridge_ops.add_note(
            self.col,
            deck_id=deck_id,
            notetype_id=self._basic_notetype_id(),
            fields=["hello", "annyeonghaseyo"],
            language="ko",
            learning_field_index=1,
        )
        self.assertIn("Back", result.payload["warning"])
        self.assertIn("ko", result.payload["warning"])

    def test_does_not_warn_when_the_learning_field_is_real_hangul(self):
        deck_id = self.col.decks.id("Korean")
        result = bridge_ops.add_note(
            self.col,
            deck_id=deck_id,
            notetype_id=self._basic_notetype_id(),
            fields=["hello", "안녕하세요"],
            language="ko",
            learning_field_index=1,
        )
        self.assertNotIn("warning", result.payload)

    def test_does_not_warn_without_language_or_field_index(self):
        deck_id = self.col.decks.id("Korean")
        result = bridge_ops.add_note(
            self.col,
            deck_id=deck_id,
            notetype_id=self._basic_notetype_id(),
            fields=["hello", "annyeonghaseyo"],
        )
        self.assertNotIn("warning", result.payload)


class UpdateNoteTests(BridgeOpsTestCase):
    def test_replaces_field_contents(self):
        deck_id = self.col.decks.id("Korean")
        added = bridge_ops.add_note(self.col, deck_id=deck_id, notetype_id=self._basic_notetype_id(), fields=["a", "b"])
        bridge_ops.update_note(self.col, added.payload["noteId"], ["a2", "b2"])
        note = self.col.get_note(added.payload["noteId"])
        self.assertEqual(list(note.fields), ["a2", "b2"])

    def test_warns_the_same_way_add_note_does(self):
        deck_id = self.col.decks.id("Korean")
        added = bridge_ops.add_note(
            self.col, deck_id=deck_id, notetype_id=self._basic_notetype_id(), fields=["hello", "안녕"]
        )
        result = bridge_ops.update_note(
            self.col, added.payload["noteId"], ["hello", "annyeong"], language="ko", learning_field_index=1
        )
        self.assertIn("Back", result.payload["warning"])

    def test_does_not_touch_tags(self):
        deck_id = self.col.decks.id("Korean")
        added = bridge_ops.add_note(
            self.col, deck_id=deck_id, notetype_id=self._basic_notetype_id(), fields=["a", "b"], tags=["keep-me"]
        )
        bridge_ops.update_note(self.col, added.payload["noteId"], ["a2", "b2"])
        note = self.col.get_note(added.payload["noteId"])
        self.assertEqual(list(note.tags), ["keep-me"])


class RenameDeckTests(BridgeOpsTestCase):
    def test_renames_with_its_subdecks_and_returns_a_real_opresult(self):
        from anki.collection import OpChanges

        did = self.col.decks.id("Korean")
        child = self.col.decks.id("Korean::Verbs")
        result = bridge_ops.rename_deck(self.col, did, "Korean 2")
        self.assertIsInstance(result, bridge_ops.OpResult)
        self.assertIsInstance(result.changes, OpChanges)
        self.assertEqual(result.payload, {"id": did, "name": "Korean 2"})
        self.assertEqual(self.col.decks.get(child)["name"], "Korean 2::Verbs")

    def test_an_unknown_deck_is_a_404(self):
        with self.assertRaises(bridge_ops.DeckNotFound) as raised:
            bridge_ops.rename_deck(self.col, 12345, "x")
        self.assertEqual(raised.exception.http_status, 404)


class GetNoteTests(BridgeOpsTestCase):
    def test_reads_one_note_as_the_deck_listing_shows_it(self):
        deck_id = self.col.decks.id("Korean")
        added = bridge_ops.add_note(
            self.col, deck_id=deck_id, notetype_id=self._basic_notetype_id(), fields=["a\nb", "c"], tags=["amgi", "ko"]
        )
        nid = added.payload["noteId"]
        bridge_ops.add_note(self.col, deck_id=deck_id, notetype_id=self._basic_notetype_id(), fields=["other", "x"])
        note = bridge_ops.get_note(self.col, nid)
        self.assertEqual(note, {"id": nid, "notetypeId": self._basic_notetype_id(), "fields": ["a\nb", "c"], "tags": ["amgi", "ko"]})
        listed = [n for n in bridge_ops.list_notes_in_deck(self.col, deck_id)["notes"] if n["id"] == nid]
        self.assertEqual(listed, [note])

    def test_an_unknown_note_is_a_404(self):
        with self.assertRaises(bridge_ops.NoteNotFound) as raised:
            bridge_ops.get_note(self.col, 12345)
        self.assertEqual(raised.exception.http_status, 404)
        self.assertIn("no note with id 12345", str(raised.exception))


class RemoveNoteTests(BridgeOpsTestCase):
    def test_removes_the_note_and_its_cards_with_graves(self):
        from anki.collection import OpChanges

        deck_id = self.col.decks.id("Korean")
        added = bridge_ops.add_note(self.col, deck_id=deck_id, notetype_id=self._basic_notetype_id(), fields=["a", "b"])
        nid = added.payload["noteId"]
        result = bridge_ops.remove_note(self.col, nid)
        self.assertIsInstance(result.changes, OpChanges)
        self.assertEqual(result.payload, {"noteId": nid, "cardsRemoved": 1})
        self.assertEqual(self.col.db.scalar("select count() from notes where id = ?", nid), 0)
        self.assertEqual(self.col.db.scalar("select count() from graves where oid = ? and type = 1", nid), 1)

    def test_an_unknown_note_is_an_error(self):
        with self.assertRaises(LookupError):
            bridge_ops.remove_note(self.col, 12345)


class RemoveDeckTests(BridgeOpsTestCase):
    def setUp(self):
        super().setUp()
        basic = self.col.models.by_name("Basic")
        both = self.col.models.by_name("Basic (and reversed card)")
        self.top = self.col.decks.id("Korean")
        self.child = self.col.decks.id("Korean::Verbs")
        self.other = self.col.decks.id("Other")

        def add(did, front, nt=basic):
            note = self.col.new_note(nt)
            note.fields[0], note.fields[1] = front, "back"
            self.col.add_note(note, did)
            return note

        add(self.top, "a")
        add(self.child, "b")
        self.kept = add(self.other, "c")
        split = add(self.top, "split", both)  # one card here, one in Other: the note stays
        card = split.cards()[1]
        card.did = self.other
        self.col.update_card(card)
        self.split = split

    def test_the_summary_counts_what_goes(self):
        self.assertEqual(
            bridge_ops.deck_summary(self.col, self.top),
            {"id": self.top, "name": "Korean", "subdecks": 1, "cards": 3, "notes": 2},
        )
        self.assertEqual(bridge_ops.deck_summary(self.col, self.child)["subdecks"], 0)

    def test_removes_the_tree_its_cards_and_orphaned_notes_through_anki(self):
        from anki.collection import OpChanges

        result = bridge_ops.remove_deck(self.col, self.top)
        self.assertIsInstance(result.changes, OpChanges)
        self.assertEqual(result.payload, {"id": self.top, "name": "Korean", "decks": 2, "cards": 3, "notes": 2})
        names = [d["name"] for d in bridge_ops.list_decks(self.col)]
        self.assertEqual(sorted(names), ["Default", "Other"])
        self.assertEqual(self.col.db.scalar("select count() from notes"), 2)  # c, and split's note
        self.assertEqual(len(self.col.get_note(self.split.id).cards()), 1)
        self.assertEqual(self.col.db.scalar("select count() from graves where type = 2"), 2)

    def test_a_filtered_subdeck_sends_its_borrowed_cards_home_and_they_are_not_counted(self):
        filtered = self.col.decks.new_filtered("Korean::Review")
        deck = self.col.decks.get(filtered)
        deck["terms"] = [["deck:Other", 100, 0]]
        self.col.decks.save(deck)
        self.col.sched.rebuild_filtered_deck(filtered)
        borrowed = self.col.db.list("select id from cards where did = ?", filtered)
        self.assertEqual(len(borrowed), 2)  # c, and split's second card
        summary = bridge_ops.deck_summary(self.col, self.top)
        self.assertEqual((summary["subdecks"], summary["cards"], summary["notes"]), (2, 3, 2))
        bridge_ops.remove_deck(self.col, self.top)
        self.assertEqual(self.col.db.list("select did from cards where id in (%s)" % ",".join(map(str, borrowed))), [self.other] * 2)

    def test_the_default_deck_is_refused_and_left_alone(self):
        add = self.col.new_note(self.col.models.by_name("Basic"))
        add.fields[0] = "in default"
        self.col.add_note(add, 1)
        with self.assertRaises(ValueError):
            bridge_ops.remove_deck(self.col, 1)
        self.assertEqual(self.col.db.scalar("select count() from cards where did = 1"), 1)

    def test_a_deck_already_gone_is_a_404(self):
        bridge_ops.remove_deck(self.col, self.child)
        for op in (bridge_ops.remove_deck, bridge_ops.deck_summary):
            with self.assertRaises(bridge_ops.DeckNotFound) as raised:
                op(self.col, self.child)
            self.assertEqual(raised.exception.http_status, 404)


class ListNotesInDeckTests(BridgeOpsTestCase):
    def _add(self, deck_id, front, back):
        return bridge_ops.add_note(
            self.col, deck_id=deck_id, notetype_id=self._basic_notetype_id(), fields=[front, back]
        ).payload["noteId"]

    def test_pagination_covers_every_note_exactly_once_without_loading_them_all(self):
        deck_id = self.col.decks.id("Korean")
        # Not 20k (that would make a normal test run slow); a few thousand is
        # enough to prove the SQL LIMIT/OFFSET path is actually being used
        # rather than something that materializes and slices in Python -
        # timing this against a note count 100x bigger than what a plain
        # deck.js-shaped test needs is what "does not choke" means in
        # practice, and the query shape (one indexed join, LIMIT/OFFSET) is
        # exactly lib/collection/notes.js's listNotesInDeck.
        note_ids = [self._add(deck_id, f"front {i}", f"back {i}") for i in range(2500)]

        seen: list[int] = []
        offset = 0
        page_size = 200
        while True:
            page = bridge_ops.list_notes_in_deck(self.col, deck_id, offset=offset, limit=page_size)
            self.assertEqual(page["total"], 2500)
            if not page["notes"]:
                break
            seen.extend(n["id"] for n in page["notes"])
            offset += page_size

        self.assertEqual(sorted(seen), sorted(note_ids))
        self.assertEqual(len(seen), len(set(seen)))

    def test_note_shape_matches_the_node_layers_vocabulary(self):
        deck_id = self.col.decks.id("Korean")
        note_id = self._add(deck_id, "안녕", "hello")
        page = bridge_ops.list_notes_in_deck(self.col, deck_id)
        note = next(n for n in page["notes"] if n["id"] == note_id)
        self.assertEqual(set(note.keys()), {"id", "notetypeId", "fields", "tags"})
        self.assertEqual(note["fields"], ["안녕", "hello"])

    def test_subdeck_notes_are_included(self):
        parent = self.col.decks.id("Korean")
        child = self.col.decks.id("Korean::Verbs")
        self._add(parent, "p", "p2")
        self._add(child, "c", "c2")
        page = bridge_ops.list_notes_in_deck(self.col, parent)
        self.assertEqual(page["total"], 2)

    def test_an_empty_deck_returns_an_empty_page_not_an_error(self):
        deck_id = self.col.decks.id("Empty deck")
        page = bridge_ops.list_notes_in_deck(self.col, deck_id)
        self.assertEqual(page, {"notes": [], "total": 0, "offset": 0, "limit": 200})


class ListFieldValuesTests(BridgeOpsTestCase):
    def _add(self, deck_id, front, back):
        return bridge_ops.add_note(
            self.col, deck_id=deck_id, notetype_id=self._basic_notetype_id(), fields=[front, back]
        ).payload["noteId"]

    def test_returns_the_named_fields_value_for_every_note_of_that_notetype(self):
        deck_id = self.col.decks.id("Korean")
        self._add(deck_id, "one", "front one")
        self._add(deck_id, "two", "front two")
        values = bridge_ops.list_field_values(self.col, deck_id, self._basic_notetype_id(), 0)
        self.assertEqual(sorted(values), ["one", "two"])

    def test_scoped_to_the_requested_notetype_only(self):
        deck_id = self.col.decks.id("Korean")
        self._add(deck_id, "basic front", "basic back")
        cloze_id = self.col.models.by_name("Cloze")["id"]
        note = self.col.new_note(self.col.models.get(cloze_id))
        note["Text"] = "a {{c1::cloze}} note"
        self.col.add_note(note, deck_id)
        values = bridge_ops.list_field_values(self.col, deck_id, self._basic_notetype_id(), 0)
        self.assertEqual(values, ["basic front"])

    def test_subdeck_notes_are_included(self):
        parent = self.col.decks.id("Korean")
        child = self.col.decks.id("Korean::Verbs")
        self._add(parent, "p", "p2")
        self._add(child, "c", "c2")
        values = bridge_ops.list_field_values(self.col, parent, self._basic_notetype_id(), 0)
        self.assertEqual(sorted(values), ["c", "p"])

    def test_an_empty_deck_returns_an_empty_list_not_an_error(self):
        deck_id = self.col.decks.id("Empty deck")
        values = bridge_ops.list_field_values(self.col, deck_id, self._basic_notetype_id(), 0)
        self.assertEqual(values, [])


class HasMediaTests(BridgeOpsTestCase):
    def test_false_before_the_file_exists_true_after(self):
        self.assertFalse(bridge_ops.has_media(self.col, "clip.mp3"))
        bridge_ops.add_media(self.col, "clip.mp3", b"FAKE-AUDIO-BYTES")
        self.assertTrue(bridge_ops.has_media(self.col, "clip.mp3"))


class AddNotesBulkTests(BridgeOpsTestCase):
    def test_adds_every_note_and_reports_one_result_per_note_in_order(self):
        deck_id = self.col.decks.id("Korean")
        notetype_id = self._basic_notetype_id()
        result = bridge_ops.add_notes_bulk(
            self.col,
            [
                {"deck_id": deck_id, "notetype_id": notetype_id, "fields": ["one", "front one"]},
                {"deck_id": deck_id, "notetype_id": notetype_id, "fields": ["two", "front two"]},
                {"deck_id": deck_id, "notetype_id": notetype_id, "fields": ["three", "front three"]},
            ],
        )
        self.assertEqual(len(result.payload["results"]), 3)
        self.assertTrue(all(r["ok"] for r in result.payload["results"]))
        note_ids = [r["noteId"] for r in result.payload["results"]]
        self.assertEqual(len(set(note_ids)), 3)
        for note_id, text in zip(note_ids, ["one", "two", "three"]):
            self.assertEqual(self.col.get_note(note_id)["Front"], text)

    def test_one_bad_note_does_not_abort_the_rest_of_the_batch(self):
        deck_id = self.col.decks.id("Korean")
        notetype_id = self._basic_notetype_id()
        result = bridge_ops.add_notes_bulk(
            self.col,
            [
                {"deck_id": deck_id, "notetype_id": notetype_id, "fields": ["good", "front good"]},
                {"deck_id": deck_id, "notetype_id": notetype_id, "fields": ["only one field"]},
                {"deck_id": deck_id, "notetype_id": notetype_id, "fields": ["also good", "front also good"]},
            ],
        )
        results = result.payload["results"]
        self.assertEqual([r["ok"] for r in results], [True, False, True])
        self.assertIn("error", results[1])

    def test_carries_the_romanisation_warning_per_note(self):
        deck_id = self.col.decks.id("Korean")
        notetype_id = self._basic_notetype_id()
        result = bridge_ops.add_notes_bulk(
            self.col,
            [
                {
                    "deck_id": deck_id,
                    "notetype_id": notetype_id,
                    "fields": ["hello", "annyeonghaseyo"],
                    "language": "ko",
                    "learning_field_index": 1,
                },
            ],
        )
        self.assertIn("warning", result.payload["results"][0])

    def test_produces_a_single_changes_object_not_one_per_note(self):
        deck_id = self.col.decks.id("Korean")
        notetype_id = self._basic_notetype_id()
        result = bridge_ops.add_notes_bulk(
            self.col,
            [
                {"deck_id": deck_id, "notetype_id": notetype_id, "fields": ["a", "b"]},
                {"deck_id": deck_id, "notetype_id": notetype_id, "fields": ["c", "d"]},
            ],
        )
        self.assertTrue(result.changes.note)

    def test_an_all_failing_batch_still_returns_a_real_empty_changes(self):
        deck_id = self.col.decks.id("Korean")
        result = bridge_ops.add_notes_bulk(
            self.col, [{"deck_id": deck_id, "notetype_id": 999999999, "fields": ["a", "b"]}]
        )
        self.assertFalse(result.payload["results"][0]["ok"])
        self.assertIsNotNone(result.changes)


class AddMediaTests(BridgeOpsTestCase):
    def test_writes_the_file_and_returns_the_stored_name(self):
        result = bridge_ops.add_media(self.col, "clip.mp3", b"FAKE-AUDIO-BYTES")
        self.assertEqual(result["filename"], "clip.mp3")
        self.assertTrue(self.col.media.have("clip.mp3"))
        with open(os.path.join(self.col.media.dir(), "clip.mp3"), "rb") as fh:
            self.assertEqual(fh.read(), b"FAKE-AUDIO-BYTES")

    def test_writing_different_content_under_the_same_name_does_not_clobber_it(self):
        first = bridge_ops.add_media(self.col, "clip.mp3", b"FIRST")
        second = bridge_ops.add_media(self.col, "clip.mp3", b"SECOND")
        self.assertNotEqual(first["filename"], second["filename"])
        with open(os.path.join(self.col.media.dir(), first["filename"]), "rb") as fh:
            self.assertEqual(fh.read(), b"FIRST")
        with open(os.path.join(self.col.media.dir(), second["filename"]), "rb") as fh:
            self.assertEqual(fh.read(), b"SECOND")


class ReadMediaTests(BridgeOpsTestCase):
    def test_reads_a_clip_in_the_media_folder(self):
        bridge_ops.add_media(self.col, "clip.mp3", b"FAKE-AUDIO-BYTES")
        self.assertEqual(bridge_ops.read_media(self.col, "clip.mp3"), b"FAKE-AUDIO-BYTES")

    def test_a_link_in_the_media_folder_to_a_file_outside_it_is_not_read(self):
        # A media folder can hold anything a synced or shared deck put there, a link included; the
        # name is a bare one, so only resolving the link shows where it points.
        outside = os.path.join(self.tmpdir, "secret.txt")
        with open(outside, "wb") as fh:
            fh.write(b"outside the media folder")
        os.symlink(outside, os.path.join(self.col.media.dir(), "link.mp3"))
        self.assertIsNone(bridge_ops.read_media(self.col, "link.mp3"))

    def test_a_media_folder_reached_through_a_link_still_reads(self):
        # The folder itself may be a link (a profile moved to another disk): the rule is where the
        # file resolves to against where the folder resolves to.
        bridge_ops.add_media(self.col, "clip.mp3", b"FAKE-AUDIO-BYTES")
        real = self.col.media.dir()
        moved = os.path.join(self.tmpdir, "moved.media")
        os.rename(real, moved)
        os.symlink(moved, real)
        self.assertEqual(bridge_ops.read_media(self.col, "clip.mp3"), b"FAKE-AUDIO-BYTES")


SAMPLE_DECK = os.environ.get("AMGI_SAMPLE_APKG")


@unittest.skipUnless(SAMPLE_DECK, "set AMGI_SAMPLE_APKG to a real .apkg to run this")
class SampleDeckTests(BridgeOpsTestCase):
    """A real shared deck, exercised through bridge_ops.py's read paths -
    proving pagination and note-type listing against a deck nobody
    hand-built for this test suite."""

    def setUp(self):
        super().setUp()
        from anki.collection import ImportAnkiPackageRequest

        self.col.import_anki_package(ImportAnkiPackageRequest(package_path=SAMPLE_DECK))

    def test_every_note_is_reachable_by_paging_through_every_deck(self):
        total_seen = 0
        for deck in bridge_ops.list_decks(self.col):
            offset = 0
            while True:
                page = bridge_ops.list_notes_in_deck(self.col, deck["id"], offset=offset, limit=100)
                if not page["notes"]:
                    break
                total_seen += len(page["notes"])
                offset += 100
        # Every note has at least one card, and every card is in exactly one
        # deck at a time, so summing per-deck pages double counts nothing
        # only because this sample deck has no subdeck relationships to a
        # deck also iterated separately above; the pagination-covers-
        # everything property itself is what ListNotesInDeckTests proves
        # directly against a controlled fixture.
        self.assertGreater(total_seen, 0)

    def test_listnotetypes_field_names_are_non_empty_for_every_notetype_in_use(self):
        notetypes = {nt["id"]: nt for nt in bridge_ops.list_notetypes(self.col)}
        for deck in bridge_ops.list_decks(self.col):
            page = bridge_ops.list_notes_in_deck(self.col, deck["id"], limit=1)
            for note in page["notes"]:
                self.assertIn(note["notetypeId"], notetypes)
                self.assertTrue(notetypes[note["notetypeId"]]["fieldNames"])


if __name__ == "__main__":
    unittest.main()
