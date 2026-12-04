#!/usr/bin/env node
'use strict';

// Drives the card template in headless Chrome, through a stand-in for Anki's
// reviewer (reviewer.html). Anki itself is not installed here, so this proves
// everything that is ordinary web behaviour - sequencing, the microphone, when
// the answer text appears, which pycmd each key sends - and nothing about
// Anki's own bridge, media server or keyboard. anki/README.md lists what that
// leaves unverified.
//
//   node tests/e2e/anki/drive.js            # both paths, headless
//   HEADLESS=false node tests/e2e/anki/drive.js
//
// Exits non-zero on the first failed check.

const { execFileSync } = require('node:child_process');
const fs = require('node:fs');
const http = require('node:http');
const os = require('node:os');
const path = require('node:path');

const ROOT = path.resolve(__dirname, '..', '..', '..');
const SKILL = path.join(ROOT, '.claude', 'skills', 'e2e-ui', 'scripts');
const fakeVoiceScript = require(path.join(SKILL, 'fakevoice.js'));
const { launch, watch } = require(path.join(SKILL, 'lib.js'));
const OUTPUT = path.join(ROOT, 'anki', 'media', '_amgi-loop.js');

const CARDS = [
    {
        Cue: 'the shop closes at six',
        CueAudio: '<audio src="prompt-1.wav"></audio>',
        Target: '가게는 여섯 시에 문을 닫아요',
        TargetAudio: '<audio src="native-1.wav"></audio>',
        TargetLanguage: 'ko',
        CueLanguage: 'en',
        Notes: '',
    },
    {
        Cue: 'see you tomorrow',
        CueAudio: '<audio src="prompt-2.wav"></audio>',
        Target: '明天见',
        TargetAudio: '<audio src="native-2.wav"></audio>',
        // amgi's own code for Mandarin, which is not a BCP-47 tag as written.
        TargetLanguage: 'zh_cn',
        CueLanguage: 'en',
        Notes: '',
    },
];

// What the status line says in each phase, and the language it names: the
// answer side's, in its own name (anki-loop.js's AMGI_STATUS and languageName).
const SAYS = {
    prompt: (name) => (name ? `Listen to the phrase, then say it in ${name}` : 'Listen to the phrase, then say it'),
    listening: (name) => (name ? `Speak the translation in ${name}` : 'Speak the translation'),
    waiting: (name) => (name ? `Say it in ${name}, then press space.` : 'Say it, then press space.'),
};

/** The front's status line as the learner sees it, and the bits of it the design fixes. */
async function statusLine(page) {
    return page.evaluate(() => {
        const text = document.querySelector('[data-amgi-status-text]');
        const hint = document.querySelector('[data-amgi-status-hint]');
        const icon = document.querySelector('[data-amgi-status-icon]');
        // The answer side has no status line at all.
        if (!text) return { absent: true, badge: false, hint: null, buttons: [] };
        const name = text.querySelector('.amgi-language-name');
        const buttons = [...document.querySelectorAll('.amgi-actions button')].filter((b) => !b.hidden);
        const iconStyle = getComputedStyle(icon);
        return {
            text: text.textContent,
            nameLang: name ? name.getAttribute('lang') : null,
            hint: hint && !hint.hidden ? hint.textContent : null,
            hintColor: hint ? getComputedStyle(hint).color : null,
            textColor: getComputedStyle(text).color,
            hasIcon: !!icon.firstElementChild && iconStyle.display !== 'none',
            badge: iconStyle.backgroundColor === 'rgb(229, 72, 77)',
            buttons: buttons.map((b) => b.textContent.replace(/\s+/g, ' ').trim()),
        };
    });
}

// --- a media folder, the way Anki serves one -------------------------------

/** A plain 16-bit mono WAV of a quiet tone, so nothing external is needed. */
function wav(seconds, hz) {
    const rate = 8000;
    const frames = Math.round(seconds * rate);
    const data = Buffer.alloc(frames * 2);
    for (let i = 0; i < frames; i++) {
        data.writeInt16LE(Math.round(6000 * Math.sin((2 * Math.PI * hz * i) / rate)), i * 2);
    }
    const header = Buffer.alloc(44);
    header.write('RIFF', 0);
    header.writeUInt32LE(36 + data.length, 4);
    header.write('WAVEfmt ', 8);
    header.writeUInt32LE(16, 16);
    header.writeUInt16LE(1, 20);
    header.writeUInt16LE(1, 22);
    header.writeUInt32LE(rate, 24);
    header.writeUInt32LE(rate * 2, 28);
    header.writeUInt16LE(2, 32);
    header.writeUInt16LE(16, 34);
    header.write('data', 36);
    header.writeUInt32LE(data.length, 40);
    return Buffer.concat([header, data]);
}

function mediaFolder() {
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'amgi-anki-'));
    // The bundle is built, not committed: the drive runs the same make rule the build does.
    execFileSync('make', ['-s', '-C', path.join(ROOT, 'anki')]);
    fs.copyFileSync(OUTPUT, path.join(dir, '_amgi-loop.js'));
    fs.copyFileSync(path.join(ROOT, 'anki', 'media', '_amgi-loop.css'), path.join(dir, '_amgi-loop.css'));
    // The note type's OWN stylesheet, which Anki applies to every card and this
    // harness used not to load at all. That gap was not academic: styling.css is
    // where the card's background, its type and its margin live, so without it
    // every check here ran against a white page in the browser's default font -
    // the two things most likely to be wrong after a visual change, and the two
    // things nothing could catch.
    fs.copyFileSync(path.join(ROOT, 'anki', 'notetype', 'styling.css'), path.join(dir, 'styling.css'));
    fs.copyFileSync(path.join(__dirname, 'reviewer.html'), path.join(dir, 'reviewer.html'));
    fs.writeFileSync(path.join(dir, 'prompt-1.wav'), wav(0.8, 320));
    fs.writeFileSync(path.join(dir, 'prompt-2.wav'), wav(0.8, 380));
    fs.writeFileSync(path.join(dir, 'native-1.wav'), wav(0.6, 440));
    fs.writeFileSync(path.join(dir, 'native-2.wav'), wav(0.6, 500));
    return dir;
}

const MIME = { '.js': 'application/javascript', '.css': 'text/css', '.html': 'text/html', '.wav': 'audio/wav' };

function serve(dir) {
    const server = http.createServer((request, response) => {
        const name = path.basename(decodeURIComponent(request.url.split('?')[0]));
        if (name === 'favicon.ico') {
            response.writeHead(204).end();
            return;
        }
        const file = path.join(dir, name);
        if (!fs.existsSync(file)) {
            if (process.env.HARNESS_DEBUG) process.stderr.write(`404 ${request.url}\n`);
            response.writeHead(404).end('no such file');
            return;
        }
        response.writeHead(200, { 'content-type': MIME[path.extname(file)] || 'application/octet-stream' });
        fs.createReadStream(file).pipe(response);
    });
    return new Promise((resolve) => {
        server.listen(0, '127.0.0.1', () => resolve({ server, port: server.address().port }));
    });
}

// --- checks ----------------------------------------------------------------

const results = [];

function check(name, condition, detail) {
    results.push({ name, ok: !!condition, detail });
    process.stdout.write(`${condition ? '  ok  ' : ' FAIL '} ${name}${detail ? ` - ${detail}` : ''}\n`);
}

const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

async function waitFor(page, predicate, { timeout = 15000, label = 'condition' } = {}) {
    const deadline = Date.now() + timeout;
    for (;;) {
        if (await page.evaluate(predicate)) return true;
        if (Date.now() > deadline) throw new Error(`timed out waiting for ${label}`);
        await sleep(50);
    }
}

/**
 * The average colour of whatever the visualizer canvas currently has drawn on
 * it (transparent pixels excluded), or null if it is blank. Sampling the
 * actual rendered pixels - not just checking the canvas got sized - is what
 * proves each audio source really gets its own colour rather than all three
 * sharing whatever the last one drew.
 */
async function dominantColor(page) {
    return page.evaluate(() => {
        const canvas = document.querySelector('[data-amgi-visualizer]');
        if (!canvas || !canvas.width) return null;
        // Read through a copy made for reading: the card's own context is drawn
        // into every frame and never read by the card, so reading it here made
        // Chrome warn that it should have been created for readback.
        if (!window.__amgiReadback) {
            window.__amgiReadback = document.createElement('canvas');
        }
        const copy = window.__amgiReadback;
        copy.width = canvas.width;
        copy.height = canvas.height;
        const reader = copy.getContext('2d', { willReadFrequently: true });
        reader.drawImage(canvas, 0, 0);
        const { data } = reader.getImageData(0, 0, canvas.width, canvas.height);
        let r = 0;
        let g = 0;
        let b = 0;
        let n = 0;
        for (let i = 0; i < data.length; i += 4) {
            if (data[i + 3] < 10) continue; // skip transparent (undrawn) pixels
            r += data[i];
            g += data[i + 1];
            b += data[i + 2];
            n += 1;
        }
        return n ? { r: r / n, g: g / n, b: b / n, n } : null;
    });
}

async function waitForColor(page, matches, { timeout = 4000, label = 'a colour' } = {}) {
    const deadline = Date.now() + timeout;
    for (;;) {
        const color = await dominantColor(page);
        if (color && matches(color)) return color;
        if (Date.now() > deadline) {
            throw new Error(`timed out waiting for ${label}, last saw ${JSON.stringify(color)}`);
        }
        await sleep(50);
    }
}

const isAmberDominant = (c) => c.r > c.g + 15 && c.r > c.b + 15;
const isGreenDominant = (c) => c.g > c.r + 10 && c.g >= c.b;
const isBlueDominant = (c) => c.b > c.r + 10 && c.b > c.g + 10;

/** The note type's two card templates: the forward card, and the reversed one (anki/notetype/*-reverse.html). */
const TEMPLATES = {
    forward: { front: 'front.html', back: 'back.html' },
    reversed: { front: 'front-reverse.html', back: 'back-reverse.html' },
};

async function startReview(page, port, direction = 'forward') {
    const files = TEMPLATES[direction];
    const front = fs.readFileSync(path.join(ROOT, 'anki', 'notetype', files.front), 'utf8');
    const back = fs.readFileSync(path.join(ROOT, 'anki', 'notetype', files.back), 'utf8');
    await page.goto(`http://127.0.0.1:${port}/reviewer.html`, { waitUntil: 'load' });
    await page.evaluate((config) => window.harness.start(config), { front, back, cards: CARDS });
}

/**
 * What .amgi-status is for (role="status"/aria-live="polite"): its own
 * subtree mutating is what makes assistive tech (re)announce it, and the
 * "stop talking" hint leaning on that - rather than a second live region of
 * its own - only actually reaches a screen reader if toggling it really is
 * such a mutation. Rather than trust that, this attaches a MutationObserver
 * scoped to .amgi-status and records every mutation whose target sits inside
 * the hint, the same signal a screen reader's own accessibility tree
 * listener reacts to.
 */
async function watchHintAnnouncements(page) {
    await page.evaluate(() => {
        window.__amgiHintMutations = [];
        const region = document.querySelector('[data-amgi-status]');
        const observer = new MutationObserver((records) => {
            for (const record of records) {
                const node = record.target.nodeType === 1 ? record.target : record.target.parentElement;
                if (node && node.closest('[data-amgi-status-hint]')) {
                    window.__amgiHintMutations.push({ type: record.type, attributeName: record.attributeName || null });
                }
            }
        });
        observer.observe(region, { subtree: true, childList: true, attributes: true, characterData: true });
    });
}

// --- the two paths ---------------------------------------------------------

async function withMicrophone(browser, port, logs) {
    process.stdout.write('\nthe hands-free path, with a microphone\n');
    const page = await browser.newPage();
    watch(page, logs);
    // 500ms of room tone, 1500ms of "speech", then silence: the detector should
    // end the turn 2500ms into the silence.
    await page.evaluateOnNewDocument(fakeVoiceScript({ leadMs: 500, speechMs: 1500 }));
    // What the card asks the microphone for (see anki-loop.js's microphone()).
    await page.evaluateOnNewDocument(() => {
        window.__micConstraints = [];
        const ask = navigator.mediaDevices.getUserMedia.bind(navigator.mediaDevices);
        navigator.mediaDevices.getUserMedia = (constraints) => {
            window.__micConstraints.push(JSON.stringify(constraints));
            return ask(constraints);
        };
    });
    await startReview(page, port);

    check(
        'the visualizer canvas is present on the front template',
        await page.evaluate(() => !!document.querySelector('[data-amgi-visualizer]'))
    );

    // Told before the mic opens what to do once it does, and in which
    // language: the note's TargetLanguage field (ko), named in itself.
    await waitFor(page, () => window.phaseIs('prompt'), { label: 'the prompt phase' });
    const duringPrompt = await statusLine(page);
    check(
        'while the cue plays, the card says to listen and then answer in the answer side\'s language',
        duringPrompt.text === SAYS.prompt('한국어'),
        duringPrompt.text
    );
    check('the language is named in a span of its own valid lang', duringPrompt.nameLang === 'ko', String(duringPrompt.nameLang));
    check('no button is offered while the cue plays', duringPrompt.buttons.length === 0, JSON.stringify(duringPrompt.buttons));
    check(
        'no recording is claimed before the microphone actually opens',
        !duringPrompt.badge && duringPrompt.hint === null,
        JSON.stringify(duringPrompt)
    );

    await watchHintAnnouncements(page);

    await waitFor(page, () => window.phaseIs('listening'), { label: 'the microphone to open' });
    const openedAt = Date.now();
    check('the microphone opens by itself after the prompt', true);
    // Chromium's echo canceller takes the page's playback as its reference,
    // and closing the microphone cut 10 to 130ms out of the answer clip that
    // starts as the turn ends, measured at the output of real Anki 26.09.5.
    const asked = await page.evaluate(() => window.__micConstraints);
    check(
        'the microphone is asked for with echo cancellation off',
        asked.length > 0 && asked.every((c) => JSON.parse(c).audio && JSON.parse(c).audio.echoCancellation === false),
        JSON.stringify(asked)
    );

    // The badge is honest by construction (reviewLoop.mjs's listen() only
    // ever runs after openMic() has resolved with a live stream), not just by
    // convention - see anki-loop.js's AMGI_STATUS. This is what proves it
    // actually renders that way, and that a screen reader would actually hear
    // the hint (see watchHintAnnouncements above), not just that the DOM node
    // exists.
    const whileListening = await statusLine(page);
    check('the red microphone badge appears the instant the mic is live', whileListening.badge, JSON.stringify(whileListening));
    check(
        'the headline says to speak the translation in the answer side\'s language',
        whileListening.text === SAYS.listening('한국어') && whileListening.nameLang === 'ko',
        whileListening.text
    );
    check(
        'under it, "Stop talking when you\'re done"',
        whileListening.hint === "Stop talking when you're done",
        String(whileListening.hint)
    );
    check(
        'the hint is in the ordinary text colour, not red',
        whileListening.hintColor === whileListening.textColor,
        `${whileListening.hintColor} against ${whileListening.textColor}`
    );
    check(
        'the buttons are "Hear it again" and "Done speaking"',
        whileListening.buttons.join(' | ') === 'Hear it again | Done speaking space',
        JSON.stringify(whileListening.buttons)
    );
    const announcedWhileOpening = await page.evaluate(() => window.__amgiHintMutations.length);
    check(
        'the hint appearing is a real mutation inside the aria-live status region, not a silent one',
        announcedWhileOpening > 0,
        `${announcedWhileOpening} mutations touched the hint`
    );

    // The canvas keeps its browser-default backing size (300x150) until
    // anki-loop.js's visualizer actually sizes and draws on it, which only
    // happens once a real AnalyserNode is feeding it - so a size change here is
    // proof the mic's own analyser (see voiceActivity.mjs) is reaching the
    // drawing code, not a second graph built for the visualizer alone.
    await waitFor(
        page,
        () => {
            const canvas = document.querySelector('[data-amgi-visualizer]');
            return !!canvas && canvas.width > 0 && canvas.width !== 300;
        },
        { label: 'the visualizer to size and draw while the microphone is open' }
    );
    check('the visualizer reacts while the microphone is open', true);

    // The mic is always the learner's own voice - drawn in the "you" colour
    // whether it is live (here) or a later "You" replay - and the fake stream's
    // 180Hz tone during its "speech" window is real enough signal to prove it.
    const micColor = await waitForColor(page, isAmberDominant, {
        label: 'the visualizer to draw the microphone in the orange "you" colour',
    });
    check('the microphone draws in the "you" colour, not the prompt or native colour', true, JSON.stringify(micColor));

    const duringListening = await page.evaluate(() => ({
        text: document.body.textContent,
        commands: window.harness.commands.map((entry) => entry.command),
    }));
    check(
        'the answer text is nowhere in the DOM while the learner speaks',
        !duringListening.text.includes(CARDS[0].Target),
        `listening-phase DOM has ${duringListening.text.trim().length} characters of text`
    );
    check(
        'nothing has been revealed or graded yet',
        duringListening.commands.length === 0,
        `commands: ${JSON.stringify(duringListening.commands)}`
    );

    await waitFor(page, () => window.phaseIs('answer'), { label: 'the turn to end on silence' });
    const turnMs = Date.now() - openedAt;
    check(
        'voice activity ends the turn on silence, not on a timeout',
        turnMs > 4000 && turnMs < 6500,
        `turn lasted ${turnMs}ms (speech ends at ~2000ms, silence window is 2500ms, the no-speech timeout is 8000ms)`
    );

    // Gone the instant the mic is not live any more, not lingering into the
    // answer: reviewLoop.mjs sets PHASE.ANSWER only after closeMic() has
    // actually stopped the tracks (see anki-loop.js's stopMicrophone), and
    // ui.phase('answer') hides the callout in that same synchronous step,
    // before the back side even renders.
    const afterListening = await statusLine(page);
    check(
        'the badge and the hint are gone once the turn ends',
        !afterListening.badge && afterListening.hint === null,
        JSON.stringify(afterListening)
    );
    const announcedByAnswer = await page.evaluate(() => window.__amgiHintMutations.length);
    check(
        'the hint disappearing is also a real mutation inside the live region, not left stale',
        announcedByAnswer > announcedWhileOpening,
        `${announcedWhileOpening} -> ${announcedByAnswer}`
    );

    const revealed = await page.evaluate(() => ({
        commands: window.harness.commands.map((entry) => entry.command),
        renders: window.harness.renders.map((entry) => entry.side),
        text: document.body.textContent,
    }));
    check('the reveal went through pycmd("ans")', revealed.commands[0] === 'ans', JSON.stringify(revealed.commands));
    check('the back side rendered', revealed.renders.join(',') === 'front,back', revealed.renders.join(','));
    check('the answer text is on the page now', revealed.text.includes(CARDS[0].Target));
    check(
        'the Target phrase carries the note\'s language as its lang',
        await page.evaluate(() => document.querySelector('.amgi-text-target').getAttribute('lang')) === 'ko'
    );

    await waitFor(
        page,
        () => {
            const el = document.querySelector('[data-amgi-target-audio] audio');
            return !!el && el.played && el.played.length > 0;
        },
        { label: 'the native audio to play' }
    );
    check('the native audio played on reveal', true);
    check(
        'the visualizer canvas is present on the back template',
        await page.evaluate(() => !!document.querySelector('[data-amgi-visualizer]'))
    );
    await waitFor(
        page,
        () => {
            const canvas = document.querySelector('[data-amgi-visualizer]');
            return !!canvas && canvas.width > 0 && canvas.width !== 300;
        },
        { label: 'the visualizer to size and draw for the automatic native playback' }
    );
    check('the visualizer reacts to the native audio on reveal', true);

    const nativeColor = await waitForColor(page, isGreenDominant, {
        label: 'the visualizer to draw the native audio in the green "native" colour',
    });
    check('the native audio draws in its own colour, not the "you" colour', true, JSON.stringify(nativeColor));

    const you = await page.evaluate(() => {
        const button = document.querySelector('[data-amgi-action="replay-you"]');
        return { present: !!button, offered: button ? !button.hidden : false };
    });
    check('the learner\'s own recording is offered for replay', you.offered, JSON.stringify(you));

    // Replaying the prompt from the answer side has to be its own colour too -
    // the source, not the phase, is what the colour is keyed to (see
    // _amgi-loop.css), so "answer phase, prompt clip" must still draw blue.
    await page.click('[data-amgi-action="replay-cue"]');
    const promptColor = await waitForColor(page, isBlueDominant, {
        label: 'replaying the prompt on the answer side to draw in the blue "prompt" colour',
    });
    check(
        'replaying the prompt from the answer side draws in the prompt colour, not the native one',
        true,
        JSON.stringify(promptColor)
    );

    // The template draws no grading row of its own any more (see item 11 in
    // the design critique this fixed, and anki-loop.js's bootBack): grading is
    // entirely Anki's own Again/Hard/Good/Easy bar's job, on every client. This
    // harness has no such bar (reviewer.html is a stand-in for the reviewer,
    // not for Anki's own chrome around it - see anki/README.md), so a real
    // grading keypress is simulated the way Anki's own native QShortcut would
    // actually reach the card: a direct pycmd("easeN") that never goes through
    // the template at all. Space and 1 are also confirmed to do nothing to the
    // template itself, since it no longer has a keydown handler on this side.
    check(
        'the card draws no grading buttons of its own any more',
        await page.evaluate(
            () => !document.querySelector('[data-amgi-action="good"]') && !document.querySelector('[data-amgi-action="again"]')
        )
    );
    const commandsBeforeKeys = await page.evaluate(() => window.harness.commands.length);
    await page.keyboard.press('Space');
    await page.keyboard.press('Digit1');
    await sleep(200);
    check(
        'space and 1 do nothing on the answer side - there is nothing left for the template to react to',
        await page.evaluate((from) => window.harness.commands.length === from, commandsBeforeKeys)
    );

    await page.evaluate(() => window.pycmd('ease3'));
    await waitFor(page, () => window.harness.cardIndex === 1, { label: 'the next card' });
    check(
        'grading through pycmd("ease3"), as Anki\'s own native shortcut would, advances the card',
        await page.evaluate(() => window.harness.commands.some((entry) => entry.command === 'ease3')),
        await page.evaluate(() => JSON.stringify(window.harness.commands.map((c) => c.command)))
    );

    // Second card, a Mandarin note, graded Again this time. Its TargetLanguage
    // field holds amgi's own code, zh_cn, which is not a tag as written.
    await waitFor(page, () => window.harness.renders.length === 3 && window.phaseIs('prompt'), {
        label: 'the second card\'s cue',
    });
    const secondPrompt = await statusLine(page);
    check(
        'amgi\'s zh_cn is named 中文, from lang.c\'s table, with lang zh-CN',
        secondPrompt.text === SAYS.prompt('中文') && secondPrompt.nameLang === 'zh-CN',
        `${secondPrompt.text} (lang ${secondPrompt.nameLang})`
    );
    // Waiting on the render count rather than on the phase: the card just
    // graded still reads "answer" until its markup is replaced.
    await waitFor(page, () => window.harness.renders.length === 4, {
        timeout: 20000,
        label: 'the second card to reveal',
    });
    await waitFor(page, () => window.phaseIs('answer'), { timeout: 20000, label: 'the second answer' });
    check(
        'and its Target phrase gets lang="zh-CN", not the raw zh_cn',
        await page.evaluate(() => document.querySelector('.amgi-text-target').getAttribute('lang')) === 'zh-CN'
    );
    await page.evaluate(() => window.pycmd('ease1'));
    await waitFor(page, () => !!document.getElementById('congrats'), { label: 'the session to finish' });
    check(
        'grading through pycmd("ease1") also advances the card',
        await page.evaluate(() => window.harness.commands.some((entry) => entry.command === 'ease1'))
    );

    const leaks = await page.evaluate(() => window.harness.leaks);
    check('the answer never appeared early, at any point in the session', leaks.length === 0, JSON.stringify(leaks));

    const order = await page.evaluate(() => window.harness.phases.map((entry) => entry.phase).join(' '));
    process.stdout.write(`  phases: ${order}\n`);
    await page.close();
}

async function withoutMicrophone(browser, port, logs) {
    process.stdout.write('\nthe fallback path, with no microphone at all\n');
    const page = await browser.newPage();
    watch(page, logs);
    // What Anki desktop does without the add-on: the request is refused.
    await page.evaluateOnNewDocument(`
    navigator.mediaDevices.getUserMedia = () =>
      Promise.reject(new DOMException('Permission denied', 'NotAllowedError'));
  `);
    await startReview(page, port);

    await waitFor(page, () => window.phaseIs('waiting'), { label: 'the no-microphone phase' });
    const waiting = await page.evaluate(() => ({
        text: document.body.textContent,
        note: document.querySelector('[data-amgi-note]').textContent,
        noteShown: !document.querySelector('[data-amgi-note]').hidden,
        commands: window.harness.commands.length,
    }));
    check('the card does not reveal itself without a microphone', waiting.commands === 0);
    check('the answer text is still nowhere in the DOM', !waiting.text.includes(CARDS[0].Target));
    check('the status line is the only instruction: no note under it', !waiting.noteShown && waiting.note.trim() === '', waiting.note);
    // Honesty in the other direction: no microphone, no claim of one.
    const noMic = await statusLine(page);
    check('the badge never claims a microphone that was never opened', !noMic.badge && noMic.hint === null, JSON.stringify(noMic));
    check('the line says to answer out loud, in the language, then press space', noMic.text === SAYS.waiting('한국어'), noMic.text);
    check('with no icon beside it', !noMic.hasIcon, JSON.stringify(noMic));
    check(
        'and the buttons are "Hear it again" and "Show answer"',
        noMic.buttons.join(' | ') === 'Hear it again | Show answer space',
        JSON.stringify(noMic.buttons)
    );

    await sleep(1200);
    check(
        'and it stays that way until a key is pressed',
        await page.evaluate(() => window.phaseIs('waiting') && window.harness.commands.length === 0)
    );

    await page.keyboard.press('Space');
    await waitFor(page, () => window.phaseIs('answer'), { label: 'space to reveal' });
    check('space reveals the card', true);
    check(
        'the reveal went through pycmd("ans")',
        await page.evaluate(() => window.harness.commands[0].command === 'ans')
    );
    check(
        'the answer text is on the page now',
        await page.evaluate((answer) => document.body.textContent.includes(answer), CARDS[0].Target)
    );

    await waitFor(
        page,
        () => {
            const el = document.querySelector('[data-amgi-target-audio] audio');
            return !!el && el.played && el.played.length > 0;
        },
        { label: 'the native audio to play' }
    );
    check('the native audio still plays', true);

    const you = await page.evaluate(() => document.querySelector('[data-amgi-action="replay-you"]').hidden);
    check('no recording is offered, because there was none', you === true);

    // The card draws no grading buttons of its own (see withMicrophone above
    // for why); a direct pycmd stands in for Anki's own grading bar, which
    // this harness does not model.
    await page.evaluate(() => window.pycmd('ease3'));
    await waitFor(page, () => window.harness.cardIndex === 1, { label: 'the next card' });
    check(
        'grading still works',
        await page.evaluate(() => window.harness.commands.some((entry) => entry.command === 'ease3'))
    );

    const leaks = await page.evaluate(() => window.harness.leaks);
    check('the answer never appeared early', leaks.length === 0, JSON.stringify(leaks));
    await page.close();
}

async function withHangingMicrophone(browser, port, logs) {
    process.stdout.write('\nthe fallback path, with a microphone permission that never settles\n');
    const page = await browser.newPage();
    watch(page, logs);
    // What real Anki desktop does (Qt 6.11, no permission-handling add-on
    // installed): getUserMedia() is left in "ask" state forever - it neither
    // resolves nor rejects. The plain-rejection scenario above does not cover
    // this; confirmed against real Anki, see anki/README.md.
    await page.evaluateOnNewDocument(`
    window.amgiLoopConfig = { micTimeoutMs: 400 };
    navigator.mediaDevices.getUserMedia = () => new Promise(() => {});
  `);
    await startReview(page, port);

    const startedAt = Date.now();
    await waitFor(page, () => window.phaseIs('waiting'), {
        timeout: 5000,
        label: 'the timeout fallback to kick in',
    });
    const elapsedMs = Date.now() - startedAt;
    check(
        'a microphone request that never settles still reaches the fallback, on the configured timeout',
        elapsedMs < 5000,
        `reached "waiting" after ${elapsedMs}ms`
    );
    check(
        'the wait for the microphone is its own visible phase, not left looking like "Listen" hung',
        await page.evaluate(() => window.harness.phases.some((entry) => entry.phase === 'requesting-mic'))
    );

    const waiting = await page.evaluate(() => ({
        text: document.body.textContent,
        note: document.querySelector('[data-amgi-note]').textContent,
        noteShown: !document.querySelector('[data-amgi-note]').hidden,
        commands: window.harness.commands.length,
    }));
    check('the card does not reveal itself once it falls back', waiting.commands === 0);
    check('the answer text is still nowhere in the DOM', !waiting.text.includes(CARDS[0].Target));
    check('the status line is the only instruction: no note under it', !waiting.noteShown && waiting.note.trim() === '', waiting.note);

    await page.keyboard.press('Space');
    await waitFor(page, () => window.phaseIs('answer'), { label: 'space to reveal after the fallback' });
    check('space still reveals the card after the timeout fallback', true);
    check(
        'the reveal went through pycmd("ans")',
        await page.evaluate(() => window.harness.commands[0].command === 'ans')
    );

    // Grading is Anki's own native bar's job (see the scenarios above); a
    // direct pycmd stands in for it, since this harness draws no such bar.
    await page.evaluate(() => window.pycmd('ease3'));
    await waitFor(page, () => window.harness.cardIndex === 1, { label: 'the next card' });
    check(
        'grading still works after a microphone request that never settled',
        await page.evaluate(() => window.harness.commands.some((entry) => entry.command === 'ease3'))
    );

    // A refusal is remembered on `store`, which survives across cards on the
    // desktop client (see anki-loop.js's onMicUnavailable/disableMic): the
    // second card must skip straight to "waiting" and never re-race the
    // timeout, and must not repeat the "no microphone" note either.
    const phasesBeforeSecondCard = await page.evaluate(() => window.harness.phases.length);
    await waitFor(page, () => window.phaseIs('waiting'), {
        label: 'the second card to skip straight to the fallback with no mic request',
    });
    const secondCardPhases = await page.evaluate(
        (from) => window.harness.phases.slice(from).map((entry) => entry.phase),
        phasesBeforeSecondCard
    );
    check(
        'a remembered mic refusal skips the "asking for the microphone" phase on the next card',
        !secondCardPhases.includes('requesting-mic'),
        JSON.stringify(secondCardPhases)
    );
    const secondNote = await page.evaluate(() => document.querySelector('[data-amgi-note]').textContent.trim());
    check('and the next card has no note under its status line either', secondNote === '', secondNote);

    const leaks = await page.evaluate(() => window.harness.leaks);
    check('the answer never appeared early', leaks.length === 0, JSON.stringify(leaks));
    await page.close();
}

async function withoutCueAudio(browser, port, logs) {
    process.stdout.write('\na card with no cue audio at all\n');
    const page = await browser.newPage();
    watch(page, logs);
    // A microphone that would otherwise work fine - the point is that a note
    // missing its own prompt must never open it, because there is nothing to
    // answer (see anki-loop.js's bootFront, hasCueAudio).
    await page.evaluateOnNewDocument(fakeVoiceScript({ leadMs: 200, speechMs: 1000 }));
    await page.evaluateOnNewDocument(`
    window.__micRequests = 0;
    const realGetUserMedia = navigator.mediaDevices.getUserMedia.bind(navigator.mediaDevices);
    navigator.mediaDevices.getUserMedia = (constraints) => {
      window.__micRequests += 1;
      return realGetUserMedia(constraints);
    };
  `);
    const front = fs.readFileSync(path.join(ROOT, 'anki', 'notetype', 'front.html'), 'utf8');
    const back = fs.readFileSync(path.join(ROOT, 'anki', 'notetype', 'back.html'), 'utf8');
    await page.goto(`http://127.0.0.1:${port}/reviewer.html`, { waitUntil: 'load' });
    const cards = [{ ...CARDS[0], CueAudio: '' }, CARDS[1]];
    await page.evaluate((config) => window.harness.start(config), { front, back, cards });

    await waitFor(page, () => window.phaseIs('waiting'), {
        label: 'a card with no cue audio to skip straight to the fallback',
    });
    check(
        'a card with no cue audio never asks for the microphone at all',
        await page.evaluate(() => window.__micRequests === 0)
    );
    const note = await page.evaluate(() => document.querySelector('[data-amgi-note]').textContent);
    check('the learner is told the card has no audio yet, not a generic mic error', /no audio yet/i.test(note), note);

    await page.keyboard.press('Space');
    await waitFor(page, () => window.phaseIs('answer'), { label: 'space to reveal a card with no cue audio' });
    check('space still reveals the card', true);

    await page.evaluate(() => window.pycmd('ease3'));
    await waitFor(page, () => window.harness.cardIndex === 1, { label: 'the next card' });
    check(
        'grading still works',
        await page.evaluate(() => window.harness.commands.some((entry) => entry.command === 'ease3'))
    );

    const leaks = await page.evaluate(() => window.harness.leaks);
    check('the answer never appeared early', leaks.length === 0, JSON.stringify(leaks));
    await page.close();
}

/**
 * What happens when Anki's own space shortcut wins the race.
 *
 * Desktop Anki binds space as a QShortcut on the main window and this card
 * binds it too; which one gets a given keypress varies from press to press
 * (see anki/README.md, "Keys"). When Anki's wins mid-sentence it reveals the
 * answer directly, so the template's handler never runs, the loop never ends
 * its turn, and closeMic() - the path that normally collects the recording -
 * is never reached. The microphone is instead shut off by boot() on the
 * answer side.
 *
 * That used to throw the take away: the learner spoke, pressed space, and the
 * answer side came up with no "Hear yourself" button at all. Nothing in this
 * template can stop Anki from winning the race, so the recording has to
 * survive it.
 */
async function hearItAgainWhileRecording(browser, port, logs, direction) {
    process.stdout.write(`\nhearing the cue again while the microphone is open (${direction} card)\n`);
    const page = await browser.newPage();
    watch(page, logs);
    // 1.5s of room tone before each take's "speech", so there is time to miss
    // the cue and press the button before anything is said.
    await page.evaluateOnNewDocument(fakeVoiceScript({ leadMs: 1500, speechMs: 1000 }));
    // Every stream the card is handed, so the drive can tell a closed
    // microphone from one left live behind the replay.
    await page.evaluateOnNewDocument(() => {
        window.__streams = [];
        const open = navigator.mediaDevices.getUserMedia.bind(navigator.mediaDevices);
        navigator.mediaDevices.getUserMedia = async (constraints) => {
            const stream = await open(constraints);
            window.__streams.push(stream);
            return stream;
        };
    });
    await startReview(page, port, direction);

    const replay = () =>
        page.evaluate(() => {
            const button = document.querySelector('[data-amgi-action="replay-cue"]');
            return { present: !!button, shown: !!button && !button.hidden, text: button ? button.textContent.trim() : '' };
        });

    // The language named is the answer side's: the note's TargetLanguage on
    // the forward card, and its CueLanguage (en) on the reversed one, which is
    // answered in the language the learner knows.
    const name = direction === 'reversed' ? 'English' : '한국어';
    await waitFor(page, () => window.phaseIs('prompt'), { label: 'the prompt phase' });
    const duringPrompt = await replay();
    check('the button is not offered while the cue is still playing', duringPrompt.present && !duringPrompt.shown, JSON.stringify(duringPrompt));
    const promptLine = await statusLine(page);
    check(`the ${direction} card's cue line`, promptLine.text === SAYS.prompt(name), promptLine.text);

    await waitFor(page, () => window.phaseIs('listening'), { label: 'the microphone to open' });
    const listeningLine = await statusLine(page);
    check(`the ${direction} card's speaking line`, listeningLine.text === SAYS.listening(name), listeningLine.text);
    const duringListening = await replay();
    check(
        'while recording, "Hear it again" is offered',
        duringListening.shown && duringListening.text === 'Hear it again',
        JSON.stringify(duringListening)
    );

    await page.click('[data-amgi-action="replay-cue"]');
    await waitFor(page, () => window.phaseIs('prompt'), { label: 'the replay to start the cue over' });
    const restarted = await page.evaluate(() => {
        const cue = document.querySelector('[data-amgi-cue-audio] audio');
        const first = window.__streams[0];
        return {
            streams: window.__streams.length,
            firstClosed: !!first && first.getTracks().every((track) => track.readyState === 'ended'),
            recorderGone: !window.__amgi.recorder,
            cuePlaying: !!cue && !cue.paused,
            cueAt: cue ? cue.currentTime : null,
            recording: !document.querySelector('[data-amgi-status-hint]').hidden || getComputedStyle(document.querySelector('[data-amgi-status-icon]')).backgroundColor === 'rgb(229, 72, 77)',
            commands: window.harness.commands.map((entry) => entry.command),
        };
    });
    check('pressing it closes the microphone before the cue plays', restarted.firstClosed && restarted.recorderGone, JSON.stringify(restarted));
    check('the badge and the hint go away with it', !restarted.recording, JSON.stringify(restarted));
    check('the cue plays again from the start', restarted.cuePlaying && restarted.cueAt < 0.5, JSON.stringify(restarted));
    check('nothing is revealed by it', restarted.commands.length === 0, JSON.stringify(restarted.commands));

    await waitFor(page, () => window.phaseIs('listening'), { label: 'a fresh turn after the replay' });
    check(
        'then a fresh turn opens a new microphone',
        await page.evaluate(() => window.__streams.length === 2 && window.__streams[1].getTracks().every((t) => t.readyState === 'live'))
    );
    check('and the button is offered again for another listen', (await replay()).shown);

    // The button just clicked still has focus: space must end the turn, as it
    // does everywhere on the front, not press "Hear it again" a second time.
    await sleep(2000);
    await page.keyboard.press('Space');
    await waitFor(page, () => window.phaseIs('answer'), { label: 'space to end the fresh turn' });
    const answered = await page.evaluate(() => ({
        streams: window.__streams.length,
        commands: window.harness.commands.map((entry) => entry.command),
    }));
    check('space on the focused button ends the turn instead of replaying', answered.streams === 2, JSON.stringify(answered));
    check('the answer is revealed once', answered.commands.join(',') === 'ans', JSON.stringify(answered.commands));
    await waitFor(page, () => !!(window.__amgi && window.__amgi.recordingUrl), { label: 'the second take to be kept' });
    // The front reads "answer" too, between the end of the turn and the back
    // rendering: wait for the back itself to be up.
    await waitFor(page, () => !!document.querySelector('[data-amgi-side="back"][data-amgi-booted]'), {
        label: 'the back side to render',
    });
    check(
        'the take from the fresh turn is offered as "Hear yourself"',
        await page.evaluate(() => !document.querySelector('[data-amgi-action="replay-you"]').hidden)
    );
    // The hero on the back is the phrase in the back's language, and its lang
    // comes from that language's one span: the note's TargetLanguage (ko) on
    // the forward card, and its CueLanguage (en) on the reversed one, whose
    // back is the language the learner knows.
    const heroLang = await page.evaluate(() => {
        const el = document.querySelector('[data-amgi-in-back-language]');
        return el ? `${el.className} ${el.getAttribute('lang')}` : 'none';
    });
    const wantLang = direction === 'reversed' ? 'en' : 'ko';
    check(`the ${direction} back's hero carries lang ${wantLang}`, heroLang === `amgi-text amgi-text-target ${wantLang}`, heroLang);
    await page.close();
}

/**
 * The names the card gives a language code: amgi's own codes from lang.c's
 * table, a tag typed by hand from Intl, and anything else as written.
 */
async function languageNames(browser, port, logs) {
    process.stdout.write('\nnaming the answer side\'s language\n');
    const page = await browser.newPage();
    watch(page, logs);
    await page.evaluateOnNewDocument(`
    navigator.mediaDevices.getUserMedia = () =>
      Promise.reject(new DOMException('Permission denied', 'NotAllowedError'));
  `);
    await startReview(page, port);
    await waitFor(page, () => !!window.amgiLoop, { label: 'the loop to load' });
    const got = await page.evaluate(() =>
        ['ko', 'zh_cn', 'zh_hk', 'ar', 'nl', 'pt-BR', 'not a tag!', ''].map((code) => [
            code,
            window.amgiLoop.languageName(code),
            window.amgiLoop.languageTag(code),
        ])
    );
    const want = [
        ['ko', '한국어', 'ko'],
        ['zh_cn', '中文', 'zh-CN'],
        // Cantonese, as amgi means it: Intl would name zh-HK 中文（香港）.
        ['zh_hk', '廣東話', 'zh-HK'],
        ['ar', 'العربية', 'ar'],
        // Outside amgi's list: Intl's name, its first letter capitalised.
        ['nl', 'Nederlands', 'nl'],
        ['pt-BR', 'Português (Brasil)', 'pt-BR'],
        // Not a tag at all: shown as written, and no lang.
        ['not a tag!', 'not a tag!', ''],
        ['', '', ''],
    ];
    for (let i = 0; i < want.length; i++) {
        check(
            `"${want[i][0]}" is named ${want[i][1] || 'nothing'}, tag ${want[i][2] || 'none'}`,
            JSON.stringify(got[i]) === JSON.stringify(want[i]),
            JSON.stringify(got[i])
        );
    }
    await page.close();
}

/**
 * The ridge's motion (anki-loop.js's RIDGE): no band ever falls faster than
 * RIDGE.MAX_FALL of the strip's height a second, whatever happens to the
 * source under it - the learner's voice going quiet, the turn ending, a clip
 * ending, or a replay cutting one clip off for another. The ridge used to
 * restart from the floor on every new source and paint the floor at once on
 * every stop; this is what holds it to gliding instead.
 *
 * It reads the visualizer's own state every animation frame
 * (store.visualizer.levels(): its clock, which is the sum of the clamped
 * frame steps, and every band's value), driven by the synthetic microphone
 * and the harness's tone clips.
 */
const MAX_FALL = 1.6;

async function ridgeMotion(browser, port, logs) {
    process.stdout.write('\nthe ridge glides across a change of source and a stop\n');
    const page = await browser.newPage();
    watch(page, logs);
    // Speech, then silence until the detector ends the turn: the ridge falls
    // on the front while the microphone is still the source.
    await page.evaluateOnNewDocument(fakeVoiceScript({ leadMs: 300, speechMs: 1200 }));
    await page.evaluateOnNewDocument((maxFall) => {
        const watch = {
            worst: 0, // the largest drop beyond MAX_FALL * dt seen, in strip heights
            fastest: 0, // the fastest fall seen, in strip heights a second
            peak: 0,
            frames: 0,
            spans: [], // each stretch of one source attached: kind, from, to (ridge seconds)
        };
        window.__ridge = watch;
        let last = null;
        let lastViz = null;
        const tick = () => {
            const viz = window.__amgi && window.__amgi.visualizer;
            const now = viz && viz.levels ? viz.levels() : null;
            if (viz !== lastViz) {
                last = null;
                lastViz = viz;
            }
            if (now) {
                watch.frames += 1;
                for (const v of now.bars) watch.peak = Math.max(watch.peak, v);
                const span = watch.spans[watch.spans.length - 1];
                const key = now.live ? now.kind : null;
                if (!span || span.kind !== key || span.viz !== viz) watch.spans.push({ kind: key, from: now.t, to: now.t, viz });
                else span.to = now.t;
                // No bands at all, once there were some, is every band at the
                // floor (a ridge thrown away and started again). A change of
                // count is a resize, which this window never has.
                const bars = !now.bars.length && last ? last.bars.map(() => 0) : now.bars;
                if (last && last.bars.length === bars.length) {
                    const dt = now.t - last.t;
                    for (let i = 0; i < bars.length; i++) {
                        const drop = last.bars[i] - bars[i];
                        watch.worst = Math.max(watch.worst, drop - maxFall * dt);
                        if (dt > 0) watch.fastest = Math.max(watch.fastest, drop / dt);
                    }
                }
                last = { t: now.t, bars };
            }
            requestAnimationFrame(tick);
        };
        requestAnimationFrame(tick);
    }, MAX_FALL);
    await startReview(page, port);

    await waitFor(page, () => window.phaseIs('answer') && window.harness.renders.length === 2, {
        label: 'the turn to end and the answer to render',
    });
    // The answer's own clip plays on reveal; let it end and the ridge settle.
    await waitFor(page, () => {
        const el = document.querySelector('[data-amgi-target-audio] audio');
        return !!el && el.ended;
    }, { label: 'the native audio to end' });
    await sleep(300);
    // Hear the answer, and a quarter of a second in, hear the cue instead:
    // a change of source mid-clip.
    await page.evaluate(() => {
        document.querySelector('[data-amgi-action="replay-native"]').click();
        setTimeout(() => document.querySelector('[data-amgi-action="replay-cue"]').click(), 250);
    });
    await waitFor(page, () => {
        const el = document.querySelector('[data-amgi-cue-audio] audio');
        return !!el && el.ended;
    }, { label: 'the cue replay to end' });
    await sleep(1500);

    const ridge = await page.evaluate(() => {
        const w = window.__ridge;
        return {
            worst: w.worst,
            fastest: w.fastest,
            peak: w.peak,
            frames: w.frames,
            spans: w.spans.map((s) => ({ kind: s.kind, seconds: +(s.to - s.from).toFixed(3) })),
        };
    });
    process.stdout.write(`  ridge: ${JSON.stringify(ridge)}\n`);
    check('the ridge was driven to real height', ridge.peak > 0.3 && ridge.frames > 100, `peak ${ridge.peak}, ${ridge.frames} frames`);
    check(
        `no band ever fell faster than ${MAX_FALL} of the strip a second, across every source change and stop`,
        ridge.worst <= 1e-9,
        `worst excess ${ridge.worst}`
    );
    check(
        'and the falls were held at that rate, not merely slow',
        ridge.fastest > MAX_FALL * 0.9,
        `fastest fall ${ridge.fastest.toFixed(3)} a second`
    );
    const kinds = ridge.spans.map((s) => s.kind);
    const cue = ridge.spans.find((s, i) => s.kind === 'cue' && kinds[i - 1] === 'native');
    check(
        'a replay that cuts the answer off draws the cue for as long as it plays',
        !!cue && cue.seconds > 0.5,
        JSON.stringify(ridge.spans)
    );
    await page.close();
}

async function whenAnkiRevealsFirst(browser, port, logs) {
    process.stdout.write('\nwhen Anki reveals the answer mid-recording\n');
    const page = await browser.newPage();
    watch(page, logs);
    // Speech that never stops, so the detector cannot end the turn on its own:
    // the only thing that ends it here is the reveal, which is the point.
    await page.evaluateOnNewDocument(fakeVoiceScript({ leadMs: 300, speechMs: 60000 }));
    await startReview(page, port);

    await waitFor(page, () => window.phaseIs('listening'), { label: 'the listening phase' });
    check(
        'the recorder is running before the answer is revealed',
        await page.evaluate(() => !!window.__amgi.recorder && window.__amgi.recorder.state === 'recording')
    );
    await new Promise((resolve) => setTimeout(resolve, 1200));

    // Anki's own shortcut, not the card's: straight to the answer, with no
    // chance for the template to end its turn first.
    await page.evaluate(() => window.pycmd('ans'));
    await waitFor(page, () => window.harness.renders.some((entry) => entry.side === 'back'), {
        label: 'the back side to render',
    });
    await waitFor(page, () => !!(window.__amgi && window.__amgi.recordingUrl), {
        label: 'the interrupted recording to be collected',
    });

    const you = await page.evaluate(() => {
        const button = document.querySelector('[data-amgi-action="replay-you"]');
        return { present: !!button, offered: button ? !button.hidden : false };
    });
    check(
        'a recording interrupted by Anki\u2019s own reveal is still offered for replay',
        you.offered,
        JSON.stringify(you)
    );

    await page.click('[data-amgi-action="replay-you"]');
    check(
        'and it plays back in the learner\u2019s own colour',
        !!(await waitForColor(page, isAmberDominant, {
            label: 'the interrupted recording to play back in the "you" colour',
        }))
    );

    // Collecting the take must not mean leaving the microphone live behind the
    // answer.
    check(
        'the microphone is released even though the loop never closed it',
        await page.evaluate(() => !window.__amgi.stream)
    );
    await page.close();
}

async function withoutAudioContext(browser, port, logs) {
    process.stdout.write('\nthe fallback path, with no Web Audio at all (no AudioContext)\n');
    const page = await browser.newPage();
    watch(page, logs);
    // A client with no Web Audio implementation is a real, not hypothetical,
    // case (see anki/README.md's client survey) and a stricter one than "the
    // permission prompt was denied": microphone() already needs an AudioContext
    // for VAD, before the visualizer existed, and the visualizer's own
    // ensureAudioContext() must degrade the exact same way - a blank visualizer
    // and a working card, never a stuck phase or a thrown error.
    await page.evaluateOnNewDocument(`
    delete window.AudioContext;
    delete window.webkitAudioContext;
  `);
    await startReview(page, port);

    check(
        'the visualizer canvas is present even with no Web Audio in the client',
        await page.evaluate(() => !!document.querySelector('[data-amgi-visualizer]'))
    );

    await waitFor(page, () => window.phaseIs('waiting'), { label: 'the no-microphone phase (no AudioContext at all)' });
    check(
        'no microphone is offered without Web Audio, and the status line asks the learner to press space',
        await page.evaluate(() => /space/i.test(document.querySelector('[data-amgi-status-text]').textContent))
    );

    await page.keyboard.press('Space');
    await waitFor(page, () => window.phaseIs('answer'), { label: 'space to reveal with no Web Audio' });
    check('space still reveals the card with no Web Audio in the client', true);

    await waitFor(
        page,
        () => {
            const el = document.querySelector('[data-amgi-target-audio] audio');
            return !!el && el.played && el.played.length > 0;
        },
        { label: 'the native audio to still play with no Web Audio' }
    );
    check('the native audio still plays with no AudioContext to route it through - never silent', true);

    // The canvas keeps its untouched browser-default backing size (300x150):
    // proof the visualizer's own sizing/drawing code never ran at all, rather
    // than running and happening to draw nothing.
    const untouched = await page.evaluate(() => {
        const canvas = document.querySelector('[data-amgi-visualizer]');
        return canvas.width === 300 && canvas.height === 150;
    });
    check('the visualizer canvas is never sized or drawn on - the card area stays blank, not broken', untouched);

    await page.click('[data-amgi-action="replay-native"]');
    await sleep(200);
    const stillUntouched = await page.evaluate(() => {
        const canvas = document.querySelector('[data-amgi-visualizer]');
        return canvas.width === 300 && canvas.height === 150;
    });
    check('replaying a clip by hand does not draw either, with no Web Audio available', stillUntouched);

    await page.evaluate(() => window.pycmd('ease3'));
    await waitFor(page, () => window.harness.cardIndex === 1, { label: 'the next card' });
    check(
        'grading still works with no Web Audio in the client',
        await page.evaluate(() => window.harness.commands.some((entry) => entry.command === 'ease3'))
    );

    const leaks = await page.evaluate(() => window.harness.leaks);
    check('the answer never appeared early', leaks.length === 0, JSON.stringify(leaks));
    await page.close();
}

async function main() {
    const dir = mediaFolder();
    const { server, port } = await serve(dir);
    const logs = [];
    const browser = await launch({
        headless: process.env.HEADLESS === 'false' ? false : 'new',
        width: 900,
        height: 760,
    });

    try {
        for (const run of [
            withMicrophone,
            withoutMicrophone,
            withHangingMicrophone,
            withoutCueAudio,
            withoutAudioContext,
            whenAnkiRevealsFirst,
            // Both directions: the reversed card is its own template, and once shipped without the button.
            (b, p, l) => hearItAgainWhileRecording(b, p, l, 'forward'),
            (b, p, l) => hearItAgainWhileRecording(b, p, l, 'reversed'),
            languageNames,
            ridgeMotion,
        ]) {
            await run(browser, port, logs);
        }
    } finally {
        await browser.close();
        server.close();
        fs.rmSync(dir, { recursive: true, force: true });
    }

    const noise = logs.filter((line) => !line.includes('favicon'));
    if (noise.length) {
        process.stdout.write(`\nbrowser log\n${noise.map((line) => `  ${line}`).join('\n')}\n`);
    }

    const failed = results.filter((result) => !result.ok);
    process.stdout.write(`\n${results.length - failed.length}/${results.length} checks passed\n`);
    process.exit(failed.length ? 1 : 0);
}

main().catch((error) => {
    process.stderr.write(`${error.stack}\n`);
    process.exit(1);
});
