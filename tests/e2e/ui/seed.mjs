// The settings every drive starts from, written where the page keeps them: cdom's store (IndexedDB
// "cdom", object store "kv"), key amgi:anki-settings:1, as the block of X-Amgi-* header lines the
// page sends with every request (ui/src/settings.c), each value percent-encoded.
//
// It is written from /__seed__, a 404 on the app's origin, so no page of the app runs before the
// settings are there. The Anki folder is left empty only when the caller says so (defaultFolder): empty
// means the server's default Anki folder, which is the user's real one unless the server runs in a fresh
// HOME, as e2e.sh's do; such a drive checks the folder the page shows before it writes anything.
export async function seed(b, at, { baseDir, collection = '', profile = '', bridgeUrl = 'http://127.0.0.1:8798', bridgeToken = '', defaultFolder = false }) {
    if (!baseDir && !defaultFolder) throw new Error('seed: no Anki folder (an empty one would be the real Anki folder)');
    await b.send('Page.navigate', { url: `${at}/__seed__` });
    for (let i = 0; i < 100 && (await b.evaluate('document.readyState')) !== 'complete'; i++) {
        await new Promise((resolve) => setTimeout(resolve, 100));
    }
    const block = [
        ['X-Amgi-Base-Dir', baseDir], ['X-Amgi-Collection', collection], ['X-Amgi-Profile', profile],
        ['X-Amgi-Bridge-Url', bridgeUrl], ['X-Amgi-Bridge-Token', bridgeToken],
    ].map(([k, v]) => `${k}: ${encodeURIComponent(v)}\n`).join('');
    const bytes = [...new TextEncoder().encode(block)].join(',');
    await b.evaluate(`new Promise((resolve, reject) => {
    const open = indexedDB.open('cdom', 1);
    open.onupgradeneeded = () => open.result.createObjectStore('kv');
    open.onsuccess = () => {
      const tx = open.result.transaction('kv', 'readwrite');
      tx.objectStore('kv').put(new Uint8Array([${bytes}]), 'amgi:anki-settings:1');
      tx.oncomplete = () => { open.result.close(); resolve(true); };
      tx.onerror = () => reject(tx.error);
    };
    open.onerror = () => reject(open.error);
  })`);
}
