/**
 * A budget for what the home page downloads before it can draw anything.
 *
 * Two separate fixes put ~1.27MB of JavaScript behind this line: WharfKit
 * became a dynamic import (934kB raw, and never fetched at all by a reader
 * with no stored session) and the vendored JIT build is minified at build
 * time (530kB to 173kB). Both are the sort of win that one stray static
 * import or one reverted plugin undoes without failing anything.
 *
 * The budget is deliberately loose — it is a tripwire for a regression of
 * that size, not a ratchet on ordinary growth. Raise it when the page
 * honestly needs more; do not raise it to make a reverted fix pass.
 */

import { test, expect } from '@playwright/test';

/** Raw (pre-gzip) bytes of script the page may fetch before it is usable. */
const BUDGET = 500 * 1024;

test.describe('the critical path', () => {
    test('stays inside its script budget', async ({ page }) => {
        const scripts = [];
        page.on('response', async (response) => {
            if (response.request().resourceType() !== 'script') return;
            try {
                scripts.push({ url: response.url(), bytes: (await response.body()).length });
            } catch (error) {
                // A response whose body is gone by the time we ask is not
                // something to fail a budget over.
            }
        });

        await page.goto('/', { waitUntil: 'load' });
        await page.waitForFunction(() => !!window.musicGraph?.ht, { timeout: 15_000 });

        const total = scripts.reduce((sum, s) => sum + s.bytes, 0);
        const detail = scripts
            .map((s) => `${s.url.split('/').pop()} ${s.bytes}`)
            .join(', ');

        expect(total, `scripts on first paint: ${detail}`).toBeLessThan(BUDGET);
    });

    test('loads the minified JIT, not the readable copy', async ({ page }) => {
        // The readable copy stays in the repo because comments all through
        // MusicGraph.js cite its line numbers; it is not what ships.
        const asked = [];
        page.on('request', (r) => asked.push(r.url()));

        await page.goto('/', { waitUntil: 'load' });

        expect(asked.some((url) => url.endsWith('/lib/jit.min.js'))).toBe(true);
        expect(asked.some((url) => url.endsWith('/lib/jit.js'))).toBe(false);
    });
});
