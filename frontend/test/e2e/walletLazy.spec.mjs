/**
 * WharfKit stays off the critical path.
 *
 * SessionKit, its web renderer and the wallet plugins are 934kB raw, 286kB
 * over the wire — two thirds of what the home page used to download before
 * the graph could be drawn, on behalf of a wallet most readers never open.
 * They are dynamic imports now, and a reader with no stored session never
 * fetches them at all.
 *
 * This is the kind of win that evaporates silently: one `import` at the top
 * of a wallet module puts the whole subtree back in the entry chunk and
 * nothing fails. So it is pinned here, by watching the network rather than
 * the bundle, because the network is what the reader pays.
 *
 * What this file watches is the *chunks*: that no separate WharfKit bundle is
 * fetched. A static import does not produce one — it folds the bytes into the
 * entry chunk, where only a weight check sees them. criticalPath.spec.mjs is
 * that check, and the two are needed together.
 */

import { test, expect } from '@playwright/test';

/** Chunk names that only exist because WharfKit was pulled in. */
const WHARFKIT = /(session\.m|web-renderer|antelope|wallet-plugin-anchor|transact-plugin-resource-provider|passkey)-[^/]*\.js/;

/**
 * @param {import('@playwright/test').Page} page
 * @param {Object} [options]
 * @param {boolean} [options.storedSession] - Pretend this browser has
 *   connected a wallet before, as WharfKit's own storage would record it.
 * @returns {Promise<string[]>} Every script URL the page requested.
 */
async function boot(page, { storedSession = false } = {}) {
    const asked = [];
    page.on('request', (r) => {
        if (r.resourceType() === 'script') asked.push(r.url());
    });

    if (storedSession) {
        await page.addInitScript(() => {
            // `wharf-${prefix}-${key}`, with SessionKit's default empty prefix.
            localStorage.setItem('wharf--session', JSON.stringify({ actor: 'someone' }));
        });
    }

    await page.route('**/api/**', (route) =>
        route.fulfill({ contentType: 'application/json', body: '{}' }));
    await page.route('**/graph/initial*', (route) =>
        route.fulfill({
            contentType: 'application/json',
            body: JSON.stringify({ nodes: [], edges: [] }),
        }));
    await page.route('**/graph/sponsored*', (route) =>
        route.fulfill({
            contentType: 'application/json',
            body: JSON.stringify({ success: true, node: null }),
        }));

    await page.goto('/', { waitUntil: 'load' });
    await page.waitForFunction(() => !!window.walletManager, { timeout: 15_000 });
    return asked;
}

test.describe('WharfKit on an ordinary visit', () => {
    test('is never downloaded', async ({ page }) => {
        const asked = await boot(page);

        // Give anything the boot kicked off a chance to be requested.
        await page.waitForTimeout(1500);

        expect(asked.filter((url) => WHARFKIT.test(url))).toEqual([]);
    });

    test('and the graph is up without it', async ({ page }) => {
        // The point of moving it is that the page is usable sooner, so the
        // absence above has to coexist with a working graph.
        await boot(page);

        expect(await page.evaluate(() => !!window.musicGraph?.ht)).toBe(true);
    });

    test('but arrives when a wallet is actually wanted', async ({ page }) => {
        // Without this the test above would also pass if the chunks were
        // renamed and the pattern stopped matching anything.
        const asked = await boot(page);

        await page.evaluate(() => window.walletManager._ensureSessionKit());
        await expect
            .poll(() => asked.filter((url) => WHARFKIT.test(url)).length, { timeout: 15_000 })
            .toBeGreaterThan(0);
    });
});

test.describe('a visitor who has connected before', () => {
    test('still has their session restored, so the skip is not overzealous', async ({ page }) => {
        // hasStoredSession() decides this, and the cost of it being wrong is
        // somebody silently logged out — much worse than a wasted download.
        const asked = await boot(page, { storedSession: true });

        await expect
            .poll(() => asked.filter((url) => WHARFKIT.test(url)).length, { timeout: 15_000 })
            .toBeGreaterThan(0);
    });
});
