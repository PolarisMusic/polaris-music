/**
 * @fileoverview Reading a Discogs artist for the submission form.
 *
 * Server-side because a browser cannot hold a credential: everything in that
 * bundle is public.
 *
 * This file used to say that pictures were the only reason — that
 * `/releases/{id}` answered anybody, so the tracklist import could read
 * Discogs straight from the page. That stopped being true. Discogs now
 * returns 401 to an unauthenticated caller, confirmed from two unrelated
 * networks with a well-formed User-Agent, and the browser import broke with
 * it. Releases and masters come through here now as well, and the anonymous
 * path in the frontend client is gone rather than left as a fallback that
 * can only fail.
 *
 * It answers the roster in the same breath, which is the part that already
 * worked: `/artists/{id}` returns `members` with or without a token, and the
 * roster is what distinguishes a band member from a session player. One call
 * now returns both, so an import that was already asking for the membership
 * list gets the photographs for free.
 *
 * Without a token it still answers, still carries the roster, and carries no
 * pictures — which is exactly what the browser could do for itself, so
 * nothing is lost by routing through here either way.
 *
 * @module api/routes/discogs
 */

import express from 'express';
import { DiscogsClient } from '../discogsClient.js';
import { sanitizeError } from '../../utils/errorSanitizer.js';

/**
 * Turn a client failure into something the submitter can act on.
 *
 * Same discipline as the Spotify and Bandcamp routes: a bare 502 is true,
 * unactionable, and identical whether the artist does not exist, the token is
 * wrong, or Discogs is rate-limiting — and each of those has a different
 * answer.
 *
 * @param {Error & {status?: number}} error
 * @param {Object} [options]
 * @param {string} [options.subject] - What was being asked for: 'artist',
 *   'release' or 'master'. Decides the wording, and for a release or master
 *   whether a missing token is described as fatal — which it now is, because
 *   Discogs stopped serving those anonymously.
 * @returns {{reason: string, message: string}|null} null when it really is a
 *   fault here and should be reported as one.
 */
export function describeFailure(error, { subject = 'artist' } = {}) {
    const status = error?.status;

    if (status === 404) {
        return {
            reason: `${subject}_not_found`,
            message: `Discogs has no ${subject} under that id.`,
        };
    }
    if (status === 401 || status === 403) {
        return {
            reason: 'refused',
            message: subject === 'artist'
                ? 'Discogs refused the request. If DISCOGS_TOKEN is set, check it is a '
                    + 'personal access token from discogs.com/settings/developers and has not '
                    + 'been revoked; the roster will still import without one, but not photos.'
                : 'Discogs refused the request. Importing a release needs a DISCOGS_TOKEN on '
                    + 'the server — Discogs no longer answers release lookups without one. Set '
                    + 'a personal access token from discogs.com/settings/developers, and check '
                    + 'it has not been revoked.',
        };
    }
    if (status === 429) {
        return {
            reason: 'rate_limited',
            message: 'Discogs is rate-limiting this server (60 requests a minute with a '
                + 'token, 25 without). Try again shortly.',
        };
    }
    if (error?.name === 'TypeError' || /fetch failed|ENOTFOUND|EAI_AGAIN/i.test(error?.message ?? '')) {
        return {
            reason: 'unreachable',
            message: 'This server could not reach Discogs.',
        };
    }
    return null;
}

/**
 * @param {Object} ctx
 * @param {Object} [ctx.config]
 * @param {Function} [ctx.writeRateLimiter]
 * @param {Object} [ctx.discogsClient] - Injectable for tests.
 * @returns {express.Router}
 */
export function createDiscogsRoutes({ config, writeRateLimiter, discogsClient } = {}) {
    const router = express.Router();
    const client = discogsClient ?? new DiscogsClient();

    /**
     * POST /api/discogs/artist
     *
     * Body: { id: string|number }
     * Returns { success, configured, artist } where `artist` carries the act's
     * own photo and its members with theirs. `configured` says whether a token
     * was in hand, which is the difference between "this band has no picture
     * on Discogs" and "this server cannot see pictures".
     */
    router.post('/artist', writeRateLimiter ?? ((req, res, next) => next()), async (req, res) => {
        try {
            const raw = req.body?.id;
            const id = typeof raw === 'number' ? String(raw) : String(raw ?? '').trim();
            // Discogs ids are positive integers. Checked rather than passed
            // through: this value goes into a path.
            if (!/^\d+$/.test(id)) {
                return res.status(400).json({
                    success: false,
                    reason: 'bad_id',
                    message: 'Provide a numeric Discogs artist id.',
                });
            }

            const artist = await client.artistWithMembers(id);

            res.json({ success: true, configured: client.isConfigured(), artist });
        } catch (error) {
            const described = describeFailure(error);
            if (described) {
                console.warn('Discogs artist lookup unavailable:', error.message);
                return res.json({ success: false, configured: client.isConfigured(), ...described });
            }

            console.error('Discogs artist lookup failed:', error.message);
            res.status(502).json(sanitizeError(error, req.requestId, {
                success: false,
                reason: 'lookup_failed',
                env: config?.env,
            }));
        }
    });

    /**
     * One handler for both, because a release and a master differ only in
     * which Discogs path answers them.
     *
     * GET rather than POST like /artist: it reads, it takes nothing but an id,
     * and it is the shape a browser caches. It carries the same limiter all
     * the same — the cost that needs bounding is the call to Discogs, which is
     * identical, and the token's budget is per server rather than per visitor.
     *
     * @param {'release'|'master'} subject
     * @returns {Function} An express handler.
     */
    const lookup = (subject) => async (req, res) => {
        try {
            const id = String(req.params.id ?? '').trim();
            // Discogs ids are positive integers. Checked rather than passed
            // through: this value goes into a path.
            if (!/^\d+$/.test(id)) {
                return res.status(400).json({
                    success: false,
                    reason: 'bad_id',
                    message: `Provide a numeric Discogs ${subject} id.`,
                });
            }

            const data = subject === 'master'
                ? await client.master(id)
                : await client.release(id);

            res.json({ success: true, configured: client.isConfigured(), [subject]: data });
        } catch (error) {
            const described = describeFailure(error, { subject });
            if (described) {
                console.warn(`Discogs ${subject} lookup unavailable:`, error.message);
                return res.json({ success: false, configured: client.isConfigured(), ...described });
            }

            console.error(`Discogs ${subject} lookup failed:`, error.message);
            res.status(502).json(sanitizeError(error, req.requestId, {
                success: false,
                reason: 'lookup_failed',
                env: config?.env,
            }));
        }
    };

    const limiter = writeRateLimiter ?? ((req, res, next) => next());
    router.get('/release/:id', limiter, lookup('release'));
    router.get('/master/:id', limiter, lookup('master'));

    return router;
}
