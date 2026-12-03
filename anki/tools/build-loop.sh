#!/bin/sh
# Builds anki/media/_amgi-loop.js out of amgi's own source: make -C anki (the rule is in anki/Makefile).
#
# The Anki template does not get its own copy of the review loop or of the voice detector. It gets
# amgi's, verbatim, with the ES module syntax removed, because an Anki card template is a classic
# script: the reviewer re-runs <script> tags by cloning them into the page (ts/reviewer/index.ts),
# and a module would neither re-execute nor load on clients that serve cards from a non-HTTP origin.
#
# The output is not committed: anki/Makefile rebuilds it from the three sources, and
# tests/anki/build-loop.test.js holds the result to the sources it was built from.
#
# The only import allowed inside the bundle is one shared file reaching for another, which
# concatenation already satisfies. Anything else means the shared code has grown a dependency that
# cannot cross into a card template, and the build stops rather than emit something subtly broken.
#
# The card names the answer side's language in that language (한국어, 中文) from amgi's own codes,
# so the code -> name table goes in too, generated from ui/wire/lang.c's LANGUAGES[], the one
# table the page and the server already share, rather than copied by hand.
#
# usage: build-loop.sh OUTPUT   (run from the repository root)
set -eu
out=$1
shared="anki/src/voiceActivity.mjs anki/src/reviewLoop.mjs"
langs=ui/wire/lang.c
host=anki/src/anki-loop.js

# A shared file as a classic script: `export ` taken off declarations, its allowed import dropped.
# The awk is last so its refusal is the function's status.
classic() {
    sed -E 's/^export[[:space:]]+((const|let|var|function|async|class)([^A-Za-z0-9_]|$))/\1/' "$1" | awk -v file="$1" '
    /^[ \t]*import([^A-Za-z0-9_]|$)/ {
        line = $0; gsub(/^[ \t]+|[ \t]+$/, "", line)
        if (line ~ /^import[ \t]+\{[^}]+\}[ \t]+from[ \t]+\x27\.\/(voiceActivity|reviewLoop)\.mjs\x27;$/) next
        printf "%s:%d: a card template cannot follow this import: %s\n", file, NR, line > "/dev/stderr"; exit 1
    }
    /^[ \t]*export[ \t]+default([^A-Za-z0-9_]|$)/ || /^[ \t]*export[ \t]*\{/ {
        line = $0; gsub(/^[ \t]+|[ \t]+$/, "", line)
        printf "%s:%d: unsupported export form: %s\n", file, NR, line > "/dev/stderr"; exit 1
    }
    { print }
  '
}

# lang.c's LANGUAGES[] rows ({"code", "name", "flag", "english"}) as a JavaScript object of code to
# its own name. A row it cannot read, or a file with no table, stops the build: a half-read table
# would leave a language quietly unnamed on every card.
lang_table() {
    awk -v file="$1" '
    function refuse(why) { printf "%s:%d: %s\n", file, NR, why > "/dev/stderr"; failed = 1; exit 1 }
    /^const lang_entry LANGUAGES\[\] = \{/ { inside = 1; print "var AMGI_LANGUAGES = {"; next }
    inside && /^\};/ { inside = 0; done = 1; print "};"; next }
    inside {
        rest = $0
        while ((i = index(rest, "{")) > 0) {
            rest = substr(rest, i + 1)
            if (!match(rest, /^"[a-z][a-z_]*", "[^"\\\x27]+"/)) refuse("a LANGUAGES row this build cannot read: " $0)
            split(substr(rest, 2, RLENGTH - 2), part, "\", \"")
            printf "    \x27%s\x27: \x27%s\x27,\n", part[1], part[2]
            rows++
        }
    }
    END { if (!failed && (!done || !rows)) { printf "%s: no LANGUAGES table found\n", file > "/dev/stderr"; exit 1 } }
    ' "$1"
}

# The text with its leading and trailing whitespace taken off, as a string's trim().
trim() {
    awk '{ l[NR] = $0 } END {
    s = 1; while (s <= NR && l[s] ~ /^[ \t\r]*$/) s++
    e = NR; while (e >= s && l[e] ~ /^[ \t\r]*$/) e--
    for (i = s; i <= e; i++) { x = l[i]; if (i == s) sub(/^[ \t\r]+/, "", x); if (i == e) sub(/[ \t\r]+$/, "", x); print x }
    }'
}

section() { # a source file name, and its code on stdin
    dashes=$((70 - ${#1})); [ "$dashes" -ge 3 ] || dashes=3
    printf '// ---- %s ' "$1"; printf '%*s' "$dashes" '' | tr ' ' '-'; printf '\n\n'; cat
}

tmp=$(mktemp "$out.XXXXXX"); trap 'rm -f "$tmp" "$tmp".*' EXIT
# A refused file stops the build here: a failure inside a pipeline would not (sh has no pipefail).
for f in $shared; do classic "$f" > "$tmp.classic.$(basename "$f")"; done
lang_table "$langs" > "$tmp.langs"
{
    echo '// GENERATED FILE - do not edit.'
    echo '//'
    echo '// Built by anki/tools/build-loop.sh (make -C anki) from:'
    for f in $shared $langs $host; do echo "//   $f"; done
    echo '//'
    echo '// Not committed: make -C anki builds it.'
    echo '// The leading underscore is deliberate: Anki never reports a media file'
    echo '// whose name starts with one as unused (rslib/src/media/check.rs), and the'
    echo '// quoted "_amgi-loop.js" in the card template is what makes the exporter'
    echo '// carry it into an .apkg (rslib/src/text.rs, UNDERSCORED_REFERENCES).'
    printf "\n(function () {\n'use strict';\n\n"
    for f in $shared; do
        trim < "$tmp.classic.$(basename "$f")" | section "$f"; printf '\n'
    done
    section "$langs (LANGUAGES: each code and its own name)" < "$tmp.langs"; printf '\n'
    trim < "$host" | section "$host"
    printf '\n})();\n'
} > "$tmp"
chmod 644 "$tmp"; mv "$tmp" "$out"; rm -f "$tmp".*; trap - EXIT
