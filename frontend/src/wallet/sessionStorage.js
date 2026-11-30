/**
 * Whether this browser has ever held a WharfKit session — answered without
 * loading WharfKit.
 *
 * Deliberately free of imports. The whole point is to decide whether to fetch
 * a 286kB dependency, so anything this module pulled in would be paid by the
 * readers it exists to spare.
 *
 * @module wallet/sessionStorage
 */

/**
 * What WharfKit prefixes its localStorage keys with.
 *
 * Its BrowserLocalStorage writes every key as `wharf-${prefix}-${name}`, and
 * SessionKit is constructed here without a prefix, so a stored session lives
 * under `wharf--session`. Matching the prefix rather than the whole key
 * survives WharfKit renaming the suffix; walletStorage.test.js reads the
 * installed package and fails if even the prefix moves, so an upgrade that
 * invalidates this is caught by the suite rather than by somebody finding
 * themselves logged out.
 */
export const WHARFKIT_STORAGE_PREFIX = 'wharf-';

/**
 * @returns {boolean} Whether a stored WharfKit session might exist.
 *
 * Errs towards yes. If localStorage cannot be read at all — private mode,
 * site data blocked, a browser that throws on access — the real restore gets
 * to decide. A chunk downloaded for nobody costs bytes; a wrongly declared
 * "no session" costs somebody their login.
 */
export function hasStoredSession() {
    try {
        for (let i = 0; i < localStorage.length; i += 1) {
            const key = localStorage.key(i);
            if (key && key.startsWith(WHARFKIT_STORAGE_PREFIX)) return true;
        }
    } catch (error) {
        return true;
    }
    return false;
}
