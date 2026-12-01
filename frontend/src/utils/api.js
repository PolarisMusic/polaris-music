/**
 * API client for Polaris Music Registry backend
 */

import { searchNodes } from './searchClient.js';

/**
 * Normalize API URL to ensure it has the /api prefix
 * @param {string} url - Base URL (with or without /api)
 * @returns {string} URL with /api prefix
 */
function normalizeApiUrl(url) {
    if (!url) return 'http://localhost:3000/api';

    // If it already ends with /api, use as-is
    if (url.endsWith('/api')) {
        return url;
    }

    // If it ends with a slash, remove it before adding /api
    const cleanUrl = url.replace(/\/$/, '');
    return `${cleanUrl}/api`;
}

const API_BASE_URL = normalizeApiUrl(import.meta.env.VITE_API_URL);

const JSON_HEADERS = { 'Content-Type': 'application/json' };

const INGEST_API_KEY = import.meta.env.VITE_INGEST_API_KEY || '';

class APIClient {
    /**
     * Prepare event for signing by normalizing and getting canonical hash
     * @param {Object} event - Event object WITHOUT signature
     * @returns {Promise<Object>} { success: true, hash, normalizedEvent }
     */
    async prepareEvent(event) {
        const response = await fetch(`${API_BASE_URL}/events/prepare`, {
            method: 'POST',
            headers: JSON_HEADERS,
            body: JSON.stringify(event),
        });

        if (!response.ok) {
            const error = await response.json();
            throw new Error(error.error || error.message || 'Failed to prepare event');
        }

        return response.json();
    }

    /**
     * Store event to off-chain storage (IPFS + S3 + Redis)
     * @param {Object} event - Complete event object with signature
     * @param {string} expectedHash - Optional expected hash for verification
     * @returns {Promise<Object>} Storage result with hash and locations
     */
    async storeEvent(event, expectedHash = null) {
        const payload = expectedHash ? { ...event, expected_hash: expectedHash } : event;

        const response = await fetch(`${API_BASE_URL}/events/create`, {
            method: 'POST',
            headers: JSON_HEADERS,
            body: JSON.stringify(payload),
        });

        if (!response.ok) {
            const error = await response.json();
            throw new Error(error.error || error.message || 'Failed to store event');
        }

        return response.json();
    }

    /**
     * Store event using anchor-auth flow (no off-chain signature required).
     * The on-chain put() transaction serves as proof of authorship.
     *
     * @param {Object} event - Event object WITHOUT sig
     * @param {string} authorAccount - Blockchain account name
     * @param {string} authorPermission - Permission (e.g. "active")
     * @param {string} [expectedHash] - Expected hash from /api/events/prepare
     * @returns {Promise<Object>} Storage result with hash and locations
     */
    async storeEventForAnchor(event, authorAccount, authorPermission, expectedHash = null) {
        const payload = {
            ...event,
            author_account: authorAccount,
            author_permission: authorPermission
        };
        if (expectedHash) payload.expected_hash = expectedHash;

        const response = await fetch(`${API_BASE_URL}/events/store-for-anchor`, {
            method: 'POST',
            headers: JSON_HEADERS,
            body: JSON.stringify(payload),
        });

        if (!response.ok) {
            const error = await response.json();
            throw new Error(error.error || error.message || 'Failed to store event for anchor');
        }

        return response.json();
    }

    /**
     * Confirm that a stored event has been anchored on-chain.
     * Completes the anchor-auth flow by linking event to blockchain tx.
     *
     * @param {Object} params
     * @param {string} params.hash - Event hash
     * @param {string} params.event_cid - IPFS CID of event
     * @param {string} params.trx_id - Blockchain transaction ID
     * @param {string} params.author_account - Account that submitted the tx
     * @param {string} [params.author_permission] - Permission used
     * @returns {Promise<Object>} Confirmation result
     */
    async confirmAnchor({ hash, event_cid, trx_id, author_account, author_permission }) {
        const response = await fetch(`${API_BASE_URL}/events/confirm-anchor`, {
            method: 'POST',
            headers: JSON_HEADERS,
            body: JSON.stringify({ hash, event_cid, trx_id, author_account, author_permission }),
        });

        if (!response.ok) {
            const error = await response.json();
            throw new Error(error.error || error.message || 'Failed to confirm anchor');
        }

        return response.json();
    }

    /**
     * Retrieve event from storage by hash
     * @param {string} hash - Event hash
     * @returns {Promise<Object>} Event object
     */
    async retrieveEvent(hash) {
        const response = await fetch(`${API_BASE_URL}/events/${hash}`);

        if (!response.ok) {
            const error = await response.json();
            throw new Error(error.error || error.message || 'Failed to retrieve event');
        }

        const data = await response.json();

        // Unwrap event from response wrapper { success, event }
        if (data && typeof data === 'object' && 'event' in data) {
            if (data.success === false) {
                throw new Error(data.error || 'retrieveEvent failed');
            }
            return data.event;
        }

        // Backward compatibility: if backend returns event directly
        return data;
    }

    /**
     * Resolve which key in an account's permission produced a signature.
     *
     * Used when the wallet does not return the signing public key. The backend
     * tries each key in the specified permission until one verifies.
     *
     * @param {string} account - Blockchain account name
     * @param {string} permission - Permission to inspect (usually "active")
     * @param {string} canonicalPayload - Canonical JSON string that was signed
     * @param {string} signature - SIG_K1_... signature to verify
     * @returns {Promise<string|null>} Matching public key or null
     */
    async resolveSigningKey(account, permission, canonicalPayload, signature) {
        try {
            const response = await fetch(`${API_BASE_URL}/crypto/resolve-signing-key`, {
                method: 'POST',
                headers: { 'Content-Type': 'application/json' },
                body: JSON.stringify({
                    account,
                    permission,
                    canonical_payload: canonicalPayload,
                    signature
                }),
            });

            if (!response.ok) {
                const error = await response.json();
                console.warn('resolve-signing-key failed:', error.error || response.status);
                return null;
            }

            const data = await response.json();
            return data.signing_key || null;
        } catch (error) {
            console.warn('resolve-signing-key request failed:', error.message);
            return null;
        }
    }

    /**
     * Search for existing entities in the database.
     * Delegates to the shared searchClient.
     *
     * @param {string} type - Entity type (person, group, label, city)
     * @param {string} query - Search query
     * @returns {Promise<Array>} Matching entities
     */
    async search(type, query) {
        // Map form field types to Neo4j labels
        const typeMap = {
            person: 'Person',
            group: 'Group',
            label: 'Label',
            city: 'City',
            track: 'Track',
            song: 'Song',
            release: 'Release'
        };
        const mapped = typeMap[type.toLowerCase()] || type;
        return searchNodes(query, { types: [mapped], limit: 10 });
    }

    /**
     * Get details for a specific entity
     * UNIMPLEMENTED: This would fetch full entity details by ID
     *
     * @param {string} type - Entity type
     * @param {string} id - Entity ID
     * @returns {Promise<Object>} Entity details
     */
    async getEntity(type, id) {
        // UNIMPLEMENTED: Would call backend entity endpoint
        // const response = await fetch(`${API_BASE_URL}/${type}/${id}`);
        // if (!response.ok) throw new Error('Entity not found');
        // return response.json();

        console.warn('Entity fetch not implemented');
        return null;
    }

    /**
     * Ingest an anchored event into the graph database (dev mode only).
     *
     * Called after a successful blockchain transaction so the graph is
     * updated immediately without needing Substreams/SHiP running.
     *
     * @param {Object} anchoredEvent - Anchored event payload (sent as request body root)
     * @param {string} anchoredEvent.content_hash - Canonical content hash
     * @param {string} anchoredEvent.payload - JSON-stringified action data
     * @param {string} anchoredEvent.action_name - Action name ("put")
     * @param {string} anchoredEvent.contract_account - Contract account name
     * @param {string} anchoredEvent.trx_id - Blockchain transaction ID
     * @param {number} anchoredEvent.timestamp - Unix epoch seconds
     * @param {number} anchoredEvent.block_num - Block number (0 in dev)
     * @param {string} anchoredEvent.block_id - Block ID (empty in dev)
     * @param {number} anchoredEvent.action_ordinal - Action ordinal (0 in dev)
     * @returns {Promise<Object>} Ingestion result
     */
    async ingestAnchoredEvent(anchoredEvent) {
        const headers = { ...JSON_HEADERS };
        if (INGEST_API_KEY) {
            headers['X-API-Key'] = INGEST_API_KEY;
        }

        const response = await fetch(`${API_BASE_URL}/ingest/anchored-event`, {
            method: 'POST',
            headers,
            body: JSON.stringify(anchoredEvent),
        });

        if (!response.ok) {
            const error = await response.json();
            throw new Error(error.error || error.message || 'Failed to ingest anchored event');
        }

        return response.json();
    }

    /**
     * Fetch likes for an account via backend chain reader
     * (Replaces direct browser RPC to chain nodes)
     *
     * @param {string} account - Blockchain account name
     * @param {number} [limit=200] - Max rows
     * @returns {Promise<Array>} Rows from the likes table
     */
    async getAccountLikes(account, limit = 200) {
        const response = await fetch(
            `${API_BASE_URL}/chain/likes/${encodeURIComponent(account)}?limit=${limit}`
        );

        if (!response.ok) {
            const error = await response.json();
            throw new Error(error.error || error.message || 'Failed to fetch likes');
        }

        const data = await response.json();
        return data.rows || [];
    }

    /**
     * Fetch vote tally for an anchor ID via backend chain reader
     * (Replaces direct browser RPC to chain nodes)
     *
     * @param {string|number} anchorId - Anchor ID
     * @returns {Promise<Object|null>} Tally row or null
     */
    async getVoteTally(anchorId) {
        const response = await fetch(
            `${API_BASE_URL}/chain/votetally/${encodeURIComponent(anchorId)}`
        );

        if (!response.ok) {
            const error = await response.json();
            throw new Error(error.error || error.message || 'Failed to fetch vote tally');
        }

        const data = await response.json();
        return data.tally || null;
    }

    /**
     * Health check
     */
    async healthCheck() {
        try {
            // Strip only a TRAILING /api. A bare .replace('/api','') removes the
            // first match anywhere in the string, which corrupts any URL whose
            // host starts with "api." — https://api.polaris.mu/api became
            // https:/.polaris.mu/api, which the browser then resolved against
            // the page origin. Worked locally only because localhost:3000/api
            // happens to have its first match at the end.
            const response = await fetch(`${API_BASE_URL.replace(/\/api\/?$/, '')}/health`);
            return response.ok;
        } catch (error) {
            return false;
        }
    }

    /**
     * Ask the backend what Spotify says an album contains.
     *
     * Goes through our API rather than Spotify directly: the client-credentials
     * flow needs a secret, and everything in this bundle is public.
     *
     * @param {string[]} links - Spotify links gathered from the form.
     * @param {string|null} [upc] - A barcode to fall back on, from the Discogs
     *   import. Ignored when a link already names the album.
     * @param {{artist?: string, album: string}|null} [name] - Artist and title
     *   to fall back on when there is no barcode either. Answers with
     *   `candidates` rather than an `album`: see chooseAlbumByTracklist.
     * @returns {Promise<{success: boolean, reason?: string, message?: string,
     *                    matched_by?: string, album?: Object,
     *                    candidates?: Object[]}>}
     */
    async getSpotifyAlbum(links, upc = null, name = null) {
        const response = await fetch(`${API_BASE_URL}/spotify/album`, {
            method: 'POST',
            headers: JSON_HEADERS,
            // Three keys, in descending order of what they prove, and all sent
            // together because the server stops at the first one that works. A
            // link names a release; a barcode names a release and is checked;
            // artist and title are guesswork, which is why that route comes
            // back as candidates for the tracklist in the form to referee
            // rather than as an answer.
            body: JSON.stringify({
                links,
                ...(upc ? { upc } : {}),
                ...(name?.album ? { album: name.album, artist: name.artist ?? '' } : {}),
            }),
        });
        // A 4xx/5xx here still carries a usable reason, and the caller shows it
        // to the submitter — so read the body rather than throwing on status.
        return response.json();
    }

    /**
     * Ask the backend what a Bandcamp page says a release contains.
     *
     * Through our API for a different reason than Spotify: there is no secret
     * to keep, because there is no API at all. Bandcamp serves no catalogue
     * endpoint, so the server reads the public page — which a browser cannot
     * do, since those pages send no CORS header.
     *
     * @param {string} url - A bandcamp.com album or track page.
     * @returns {Promise<{success: boolean, reason?: string, message?: string,
     *                    album?: Object}>}
     */
    async getBandcampAlbum(url) {
        const response = await fetch(`${API_BASE_URL}/bandcamp/album`, {
            method: 'POST',
            headers: JSON_HEADERS,
            body: JSON.stringify({ url }),
        });
        // As with Spotify: a 4xx/5xx still carries a reason worth showing.
        return response.json();
    }

    /**
     * Ask the backend about a Discogs artist, pictures included.
     *
     * Through our API for the one reason the tracklist import is not: Discogs
     * serves no `images` to an unauthenticated request, and a browser cannot
     * hold a token because this bundle is public. The roster rides along,
     * since one call answers both.
     *
     * @param {string|number} id - A Discogs artist id.
     * @returns {Promise<{success: boolean, configured?: boolean, reason?: string,
     *                    message?: string, artist?: Object}>}
     */
    async getDiscogsArtist(id) {
        const response = await fetch(`${API_BASE_URL}/discogs/artist`, {
            method: 'POST',
            headers: JSON_HEADERS,
            body: JSON.stringify({ id }),
        });
        return response.json();
    }

    /**
     * A Discogs release or master, fetched by the server.
     *
     * This used to be read straight from the page — Discogs answered
     * `/releases/{id}` to anybody, so there was nothing a server could add.
     * It now returns 401 without a token, so the import comes through here.
     *
     * Returns the release body itself and throws on failure, which is the
     * contract the browser client had: the import's own try/catch already
     * turns a thrown message into something the submitter reads.
     *
     * @param {'release'|'master'} kind
     * @param {string|number} id
     * @returns {Promise<Object>} The release as Discogs returns it.
     * @throws {Error} With the server's explanation, which names a missing
     *   token where that is the cause.
     */
    async getDiscogsRecord(kind, id) {
        const response = await fetch(`${API_BASE_URL}/discogs/${kind}/${encodeURIComponent(id)}`);
        const body = await response.json().catch(() => null);

        if (body?.success && body[kind]) return body[kind];

        throw new Error(body?.message
            || `Discogs ${kind} lookup failed (${response.status})`);
    }

    /**
     * Ask what the same recordings are called on other services.
     *
     * By ISRC where a catalogue can be asked that way, and by platform link
     * where it cannot — Odesli resolves every service at once and takes only a
     * link. The answer is keyed by the id each row was sent under, then by
     * service, and a recording a service does not have is simply absent.
     *
     * @param {Array<{id: string, isrc?: string, url?: string}>} tracks
     * @returns {Promise<{success: boolean, reason?: string, message?: string,
     *                    links?: Record<string, Record<string, string>>,
     *                    services?: string[], providers?: string[]}>}
     */
    async resolveCrossServiceLinks(tracks) {
        const response = await fetch(`${API_BASE_URL}/links/resolve`, {
            method: 'POST',
            headers: JSON_HEADERS,
            // Both identifiers per row, because the providers disagree about
            // which they take: a catalogue is asked by ISRC, Odesli by link.
            // The id is this caller's handle on the row, so the answer comes
            // back addressed to it whichever identifier resolved it.
            body: JSON.stringify({ tracks }),
        });
        return response.json();
    }
}

export const api = new APIClient();
