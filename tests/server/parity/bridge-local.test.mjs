// The bridge is the amgi add-on in Anki on this computer, listening on 127.0.0.1 alone
// (bridge_server.py's BIND_HOST). Its address comes in a request header (X-Amgi-Bridge-Url), so a
// page or a tool that can reach the server could otherwise make it send requests, the token with
// them, to any host it names. The server sends to 127.0.0.1 or localhost only: any other address is
// refused with a 400 that says so, before a byte goes out (server/collection/bridge.c, local_host).
import { test, before, after } from 'node:test';
import assert from 'node:assert/strict';
import net from 'node:net';
import os from 'node:os';
import { startServer } from './servers.mjs';

/** A listener on every interface, and this machine's first address that is not loopback. */
function elsewhere() {
    const seen = [];
    const server = net.createServer((socket) => {
        seen.push(socket.remoteAddress);
        socket.on('error', () => {});
        socket.destroy();
    });
    const ip = Object.values(os.networkInterfaces()).flat()
        .find((i) => i && i.family === 'IPv4' && !i.internal)?.address;
    return new Promise((resolve) => server.listen(0, '0.0.0.0', () => resolve({
        ip, port: server.address().port, seen, close: () => new Promise((r) => server.close(r)),
    })));
}

let app;
let other;
before(async () => {
    app = await startServer();
    other = await elsewhere();
});
after(async () => {
    await app?.stop();
    await other?.close();
});

test('a bridge address off this computer is refused with a 400 that says why, and nothing is sent to it', async () => {
    const urls = [
        'http://example.invalid:8798',
        `http://127.0.0.1.example.invalid:${other.port}`,
        `http://127.0.0.1@example.invalid:${other.port}`,
        'https://example.invalid',
    ];
    // Where the machine has an address of its own besides loopback, the request would land on it.
    if (other.ip) urls.push(`http://${other.ip}:${other.port}`);
    for (const url of urls) {
        for (const path of ['/api/anki/status', '/api/anki/decks']) {
            const headers = { 'x-amgi-bridge-url': encodeURIComponent(url), 'x-amgi-bridge-token': 'tok' };
            const response = await fetch(new URL(path, app.url), { headers });
            const text = await response.text();
            assert.equal(response.status, 400, `${url} ${path}: refused (${response.status} ${text})`);
            assert.match(text, /must be on this computer/, `${url} ${path}: says why`);
        }
    }
    assert.deepEqual(other.seen, [], 'no request reached the other address');
});

test('127.0.0.1 and localhost, in any case, are the bridge\'s addresses', async () => {
    for (const url of [`http://127.0.0.1:${other.port}`, `http://localhost:${other.port}`, `http://LocalHost:${other.port}/`]) {
        other.seen.length = 0;
        const headers = { 'x-amgi-bridge-url': encodeURIComponent(url), 'x-amgi-bridge-token': 'tok' };
        const response = await fetch(new URL('/api/anki/status', app.url), { headers });
        await response.arrayBuffer();
        assert.notEqual(response.status, 400, `${url}: not refused`);
        assert.ok(other.seen.length > 0, `${url}: the probe went out`);
    }
});
