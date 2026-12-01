/**
 * The Discogs attribution notice.
 *
 * Required by the Discogs API terms, which is the whole reason it is pinned:
 * a notice is easy to delete in a tidy-up, nothing else breaks when it goes,
 * and the consequence of it being gone is not a bug report but a terms
 * violation.
 *
 * Visibility is asserted, not just presence. The obvious place to put this on
 * the submission page was inside the import panel, which is a collapsed
 * <details> — a notice nobody has expanded is not displayed.
 */

import { test, expect } from '@playwright/test';

const NOTICE = /uses Discogs’ API but is not affiliated with, sponsored or endorsed by Discogs/;
const TRADEMARK = /‘Discogs’ is a trademark of Zink Media, LLC\./;

test.describe('on the submission page', () => {
    test('the notice is on the page without opening anything', async ({ page }) => {
        await page.goto('/submit', { waitUntil: 'domcontentloaded' });

        const notice = page.locator('.site-footer .attribution');
        await expect(notice).toBeVisible();
        await expect(notice).toHaveText(NOTICE);
        await expect(notice).toHaveText(TRADEMARK);
    });

    test('and is not inside the collapsed import panel', async ({ page }) => {
        // Where it would have been natural to put it, and wrong.
        await page.goto('/submit', { waitUntil: 'domcontentloaded' });

        await expect(page.locator('.discogs-import .attribution')).toHaveCount(0);
    });
});

test.describe('on the graph page', () => {
    test('it sits at the foot of the details panel', async ({ page }) => {
        // It began in the bottom bar, where the button row is centred: the
        // free margin beside it narrows with the viewport, and at 800px the
        // notice ran straight into "Submit a Project". The info panel has a
        // width of its own at every size.
        await page.goto('/', { waitUntil: 'domcontentloaded' });

        const notice = page.locator('#info-viewer .info-attribution');
        await expect(notice).toBeVisible();
        await expect(notice).toHaveText(NOTICE);
        await expect(notice).toHaveText(TRADEMARK);
    });

    test('and does not collide with the bottom bar', async ({ page }) => {
        // The specific failure that moved it. Checked at the width it broke.
        await page.setViewportSize({ width: 800, height: 900 });
        await page.goto('/', { waitUntil: 'domcontentloaded' });

        const notice = await page.locator('.info-attribution').boundingBox();
        const bar = await page.locator('#bottom-bar').boundingBox();

        expect(notice).not.toBeNull();
        expect(notice.y + notice.height).toBeLessThanOrEqual(bar.y + 1);
    });

    test('and on a phone the menu carries it, since the panel is a collapsed sheet',
        async ({ page }) => {
            await page.setViewportSize({ width: 390, height: 844 });
            await page.goto('/', { waitUntil: 'domcontentloaded' });
            await page.click('#top-bar-menu-toggle');

            const notice = page.locator('#top-bar-menu .top-bar-menu-note');
            await expect(notice).toBeVisible();
            await expect(notice).toHaveText(NOTICE);
            await expect(notice).toHaveText(TRADEMARK);
        });
});
