'use strict';

// The note type's two directions are separate templates (anki/notetype/front.html and
// front-reverse.html, back.html and back-reverse.html) driven by one script, which finds its
// controls by their data-amgi-* hooks and quietly skips any that are missing. So a control
// added to one direction and not the other fails nowhere: the reversed card just lacks it,
// as "Hear it again" once did. Each pair must carry the same hooks.
//
//   node --test tests/anki/    (or npm test at the repo root)

const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const test = require('node:test');

const NOTETYPE = path.join(__dirname, '..', '..', 'anki', 'notetype');

/** Every data-amgi-* attribute in a template, with its value when it has one, comments removed. */
function hooks(file) {
    const html = fs.readFileSync(path.join(NOTETYPE, file), 'utf8').replace(/<!--[\s\S]*?-->/g, '');
    return [...new Set(html.match(/data-amgi-[a-z-]+(="[^"]*")?/g))].sort();
}

for (const [forward, reversed] of [
    ['front.html', 'front-reverse.html'],
    ['back.html', 'back-reverse.html'],
]) {
    test(`${reversed} has every control ${forward} has`, () => {
        const want = hooks(forward);
        assert.ok(want.includes('data-amgi-action="replay-cue"'), `${forward} should offer "Hear it again"`);
        assert.deepEqual(hooks(reversed), want);
    });
}
