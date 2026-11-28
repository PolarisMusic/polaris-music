/**
 * The probe that decides whether a reader downloads WharfKit at all.
 *
 * Getting this wrong in one direction wastes 286kB; getting it wrong in the
 * other logs somebody out. The last test here is a canary on WharfKit's own
 * storage key, so an upgrade that moves it fails the suite instead of
 * quietly signing everyone out.
 */

import { readFileSync, existsSync } from 'fs';
import { resolve, dirname } from 'path';
import { fileURLToPath } from 'url';
import {
    hasStoredSession,
    WHARFKIT_STORAGE_PREFIX,
} from '../../../frontend/src/wallet/sessionStorage.js';

const here = dirname(fileURLToPath(import.meta.url));

/** @param {Object<string,string>|Error} contents - Keys, or what to throw. */
function withLocalStorage(contents) {
    if (contents instanceof Error) {
        Object.defineProperty(globalThis, 'localStorage', {
            configurable: true,
            get() { throw contents; },
        });
        return;
    }
    const keys = Object.keys(contents);
    Object.defineProperty(globalThis, 'localStorage', {
        configurable: true,
        value: { length: keys.length, key: (i) => keys[i] ?? null },
    });
}

afterEach(() => {
    delete globalThis.localStorage;
});

describe('hasStoredSession', () => {
    it('is false for a browser that has never connected a wallet', () => {
        withLocalStorage({});

        expect(hasStoredSession()).toBe(false);
    });

    it('is true once WharfKit has stored a session', () => {
        withLocalStorage({ 'wharf--session': '{}' });

        expect(hasStoredSession()).toBe(true);
    });

    it('is true for any wharf- key, not just the one we know of', () => {
        // WharfKit may rename the suffix; the prefix is what is matched.
        withLocalStorage({ 'wharf--sessions': '[]' });

        expect(hasStoredSession()).toBe(true);
    });

    it('ignores everything the site stores for its own purposes', () => {
        withLocalStorage({ 'polaris:favorites': '[]', theme: 'dark' });

        expect(hasStoredSession()).toBe(false);
    });

    it('assumes a session when storage cannot be read at all', () => {
        // Private mode and blocked site data both throw on access. Spending
        // the download is the recoverable mistake; skipping a real restore is
        // not.
        withLocalStorage(new Error('access denied'));

        expect(hasStoredSession()).toBe(true);
    });
});

describe('the assumption this rests on', () => {
    const kit = resolve(here, '../../../frontend/node_modules/@wharfkit/session/lib/session.m.js');
    const installed = existsSync(kit);

    (installed ? it : it.skip)('still matches how WharfKit builds its storage keys', () => {
        const source = readFileSync(kit, 'utf8');

        // If this fails, WharfKit changed its key scheme: re-read
        // BrowserLocalStorage.storageKey and update WHARFKIT_STORAGE_PREFIX,
        // or the skip will start logging connected users out.
        expect(source).toMatch(
            new RegExp('storageKey\\(key\\)\\s*\\{\\s*return\\s*`' + WHARFKIT_STORAGE_PREFIX)
        );
    });
});
