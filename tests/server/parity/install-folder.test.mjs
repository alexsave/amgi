// POST /api/anki/install writes amgi's add-ons into <Anki folder>/addons21 and prunes, from amgi's
// own add-on folders there, every file this build does not ship. A folder named in a header or the
// request body (the setting's override) must be one Anki has made: one holding prefs21.db, which Anki
// writes the first time it opens. The default folder, which the server works out itself, is
// installed into before Anki has ever run: Anki's first launch keeps a pre-made Anki2 and loads its
// addons21. And it only prunes a folder of amgi's own: an add-on folder that is a link points
// somewhere else, whose files are not amgi's to delete (server/amgi/install.c, anki_folder and
// own_folder).
import { test, before, after } from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { WIRE_MIME, decode, encode } from '../../../ui/wire/wire.mjs';
import { startServer } from './servers.mjs';

let app;
let top;
before(async () => {
    app = await startServer();
    top = fs.mkdtempSync(path.join(os.tmpdir(), 'amgi-install-folder-'));
});
after(async () => {
    await app?.stop();
    if (top) fs.rmSync(top, { recursive: true, force: true });
});

async function install(dir) {
    const response = await fetch(new URL('/api/anki/install', app.url), {
        method: 'POST',
        headers: { 'content-type': WIRE_MIME, ...(dir ? { 'x-amgi-base-dir': encodeURIComponent(dir) } : {}) },
        body: encode('q_install', dir ? { baseDirOverride: dir } : {}),
    });
    const bytes = Buffer.from(await response.arrayBuffer());
    return { status: response.status, error: response.status === 200 ? null : decode('error', bytes)?.error };
}

test('a folder Anki has not made is refused, and nothing in it is written or removed', async () => {
    const dir = path.join(top, 'not-anki');
    fs.mkdirSync(path.join(dir, 'addons21', 'amgi_bridge'), { recursive: true });
    fs.writeFileSync(path.join(dir, 'addons21', 'amgi_bridge', 'notes.txt'), 'mine');
    const r = await install(dir);
    assert.equal(r.status, 409, `refused (${r.status} ${r.error})`);
    assert.match(r.error, /No Anki data folder at .*open it once/);
    assert.equal(fs.readFileSync(path.join(dir, 'addons21', 'amgi_bridge', 'notes.txt'), 'utf8'), 'mine', 'the file is still there');
    assert.ok(!fs.existsSync(path.join(dir, 'addons21', 'amgi_mic')), 'no add-on was written');
});

test('an amgi add-on folder that is a link is refused, and what it points at is left alone', async () => {
    const dir = path.join(top, 'linked');
    const elsewhere = path.join(top, 'elsewhere');
    fs.mkdirSync(path.join(dir, 'addons21'), { recursive: true });
    fs.mkdirSync(elsewhere);
    fs.writeFileSync(path.join(dir, 'prefs21.db'), '');
    fs.writeFileSync(path.join(elsewhere, 'precious.txt'), 'keep me');
    fs.symlinkSync(elsewhere, path.join(dir, 'addons21', 'amgi_bridge'));
    const r = await install(dir);
    assert.equal(r.status, 409, `refused (${r.status} ${r.error})`);
    assert.match(r.error, /amgi_bridge is a link/);
    assert.deepEqual(fs.readdirSync(elsewhere), ['precious.txt'], 'nothing removed from or written to where the link points');
});

test('a folder Anki has made gets the add-ons, and a stale file in them goes', async () => {
    const dir = path.join(top, 'anki');
    fs.mkdirSync(path.join(dir, 'addons21', 'amgi_bridge'), { recursive: true });
    fs.writeFileSync(path.join(dir, 'prefs21.db'), '');
    fs.writeFileSync(path.join(dir, 'addons21', 'amgi_bridge', 'stale.py'), 'old');
    const r = await install(dir);
    assert.equal(r.status, 200, `installed (${r.status} ${r.error})`);
    for (const addon of ['amgi_mic', 'amgi_bridge']) assert.ok(fs.existsSync(path.join(dir, 'addons21', addon, '__init__.py')), `${addon} is there`);
    assert.ok(!fs.existsSync(path.join(dir, 'addons21', 'amgi_bridge', 'stale.py')), 'the file this build does not ship is gone');
});

test('the default folder is installed into before Anki has ever opened: its Anki2 and addons21 are made', async () => {
    const anki2 = path.join(app.home, 'Library', 'Application Support', 'Anki2');
    assert.ok(!fs.existsSync(anki2), 'Anki has never run in this home');
    const r = await install(null);
    assert.equal(r.status, 200, `installed (${r.status} ${r.error})`);
    for (const addon of ['amgi_mic', 'amgi_bridge']) assert.ok(fs.existsSync(path.join(anki2, 'addons21', addon, '__init__.py')), `${addon} is there`);
    assert.ok(!fs.existsSync(path.join(anki2, 'prefs21.db')), 'nothing of Anki\'s own is made: its first launch does that');
});
