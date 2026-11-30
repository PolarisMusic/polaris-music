/**
 * Wallet Manager for Polaris Music Registry
 *
 * Handles WharfKit SessionKit integration for wallet connection and transaction signing.
 */

// WharfKit is imported dynamically, not here. SessionKit, its web renderer
// and the wallet plugins come to 934kB raw — 286kB over the wire, which was
// two thirds of the home page's critical-path JavaScript and sat in front of
// the graph for every reader, including the ones who never sign anything.
// See _buildSessionKit, and hasStoredSession for the readers who skip it
// altogether.
import { POLARIS_ABI } from '../contracts/polarisAbi.js'; // Local ABI fallback for test/dev only
import { CHAIN_ID, RPC_URL, CONTRACT_ACCOUNT, USE_LOCAL_ABI, WEBAUTHN_KEYS } from '../config/chain.js';
import { resolveResourceProvider } from '../config/resourceProvider.js';
import { hasStoredSession } from './sessionStorage.js';

export class WalletManager {
    constructor(config = {}) {
        // Use centralized chain config (prevents config drift between components)
        const chainId = config.chainId || CHAIN_ID;
        const rpcUrl = config.rpcUrl || RPC_URL;
        const contractAccount = config.contractAccount || CONTRACT_ACCOUNT;

        // Runtime guard: ensure config is present when not using local ABI fallback
        if (!USE_LOCAL_ABI && !contractAccount) {
            throw new Error(
                'CONTRACT_ACCOUNT must be set when USE_LOCAL_ABI is false. ' +
                'Set VITE_CONTRACT_ACCOUNT in .env or docker-compose.yml'
            );
        }

        this.config = {
            appName: config.appName || 'Polaris Music Registry',
            chainId,
            rpcUrl,
            contractAccount,
            useLocalAbi: config.useLocalAbi !== undefined ? config.useLocalAbi : USE_LOCAL_ABI,
            ...config
        };

        this.sessionKit = null;
        /** The in-flight or finished _buildSessionKit, so it runs once. */
        this._kitPromise = null;
        this.session = null;
        this.publicKey = null; // Cached public key from blockchain
        this.listeners = {
            onConnect: [],
            onDisconnect: [],
            onError: []
        };
    }

    /**
     * Build the SessionKit, once, on the first call that needs it.
     *
     * @returns {Promise<Object>} The SessionKit.
     */
    _ensureSessionKit() {
        if (!this._kitPromise) this._kitPromise = this._buildSessionKit();
        return this._kitPromise;
    }

    /**
     * Fetch WharfKit and assemble the kit.
     *
     * The six imports go out together rather than in sequence: they are
     * independent, and awaited one after another they would serialise six
     * round trips in front of the login the user has just asked for.
     *
     * @returns {Promise<Object>} The SessionKit.
     */
    async _buildSessionKit() {
        const [
            { SessionKit },
            { WebRenderer },
            { WalletPluginAnchor },
            { TransactPluginResourceProvider },
            { WalletPluginPasskey },
            { passkeysSupported },
        ] = await Promise.all([
            import('@wharfkit/session'),
            import('@wharfkit/web-renderer'),
            import('@wharfkit/wallet-plugin-anchor'),
            import('@wharfkit/transact-plugin-resource-provider'),
            import('./WalletPluginPasskey.js'),
            import('./passkey.js'),
        ]);

        // Define blockchain chains
        const chains = [{
            id: this.config.chainId,
            url: this.config.rpcUrl
        }];

        // Anchor, and a passkey where both ends can manage it.
        //
        // CloudWallet was registered here for years and could never have
        // worked: its supportedChains holds exactly one entry, WAX mainnet,
        // while this app runs Jungle4 and EOS. WharfKit filtered it out of
        // every login modal, so it was an unreachable option that still had to
        // be installed, bundled and upgraded. docs/13-user-onboarding.md §2
        // records the finding; the dependency is gone.
        //
        // Two conditions on the passkey, and both are that same lesson: the
        // chain must have WEBAUTHN_KEY activated or the signatures are not
        // signatures, and the browser must have an authenticator or the option
        // leads to a dialog that cannot open. supportedChains is set as well
        // as checked, so WharfKit's own filter agrees with this one.
        const walletPlugins = [
            new WalletPluginAnchor()
        ];

        if (WEBAUTHN_KEYS && passkeysSupported()) {
            walletPlugins.push(new WalletPluginPasskey({
                supportedChains: [this.config.chainId],
            }));
        }

        // Ask a resource provider to cover CPU and NET, when one answers for
        // this chain. Registered as a transact plugin so it sits in front of
        // every action the site pushes — put, like, vote, stake — rather than
        // being wired per call site and forgotten at the next one.
        this.resourceProvider = resolveResourceProvider(import.meta.env);
        const transactPlugins = this.resourceProvider
            ? [new TransactPluginResourceProvider(this.resourceProvider)]
            : [];

        // Create SessionKit instance.
        //
        // Two arguments, not one: SessionKit takes what the app *is* first
        // (name, chains, UI, wallets) and how it *behaves* second. transactPlugins
        // belongs to the second, and passing it in the first is accepted in
        // silence — the kit just falls back to its own default plugin list and
        // the provider never runs.
        this.sessionKit = new SessionKit({
            appName: this.config.appName,
            chains,
            ui: new WebRenderer(),
            walletPlugins
        }, {
            transactPlugins
        });

        console.log('WalletManager initialized:', {
            chainId: this.config.chainId,
            rpcUrl: this.config.rpcUrl,
            contractAccount: this.config.contractAccount,
            resourceProvider: this.resourceProvider
                ? Object.values(this.resourceProvider.endpoints)[0]
                : 'none'
        });

        return this.sessionKit;
    }

    /**
     * Fetch public key from blockchain for the given account and permission
     * @param {string} accountName - Account name
     * @param {string} permission - Permission name (e.g., "active")
     * @returns {Promise<string>} Public key (e.g., "EOS6...")
     * @throws {Error} If account not found or permission not found
     */
    async fetchPublicKey(accountName, permission) {
        try {
            const response = await fetch(`${this.config.rpcUrl}/v1/chain/get_account`, {
                method: 'POST',
                headers: { 'Content-Type': 'application/json' },
                body: JSON.stringify({ account_name: accountName })
            });

            if (!response.ok) {
                throw new Error(`Failed to fetch account: ${response.status} ${response.statusText}`);
            }

            const accountData = await response.json();

            // Find the matching permission
            const perm = accountData.permissions.find(p => p.perm_name === permission);
            if (!perm) {
                throw new Error(`Permission '${permission}' not found for account '${accountName}'`);
            }

            // Get the first key from required_auth
            if (!perm.required_auth?.keys?.length) {
                throw new Error(`No keys found in permission '${permission}' for account '${accountName}'`);
            }

            const publicKey = perm.required_auth.keys[0].key;
            console.log(`Fetched public key for ${accountName}@${permission}:`, publicKey);

            return publicKey;
        } catch (error) {
            console.error('Failed to fetch public key:', error);
            throw new Error(`Cannot fetch public key for ${accountName}@${permission}: ${error.message}`);
        }
    }

    /**
     * Lazily fetch and cache the public key — only call this in flows that
     * truly need the on-chain key (e.g., release submission). Login and
     * restore deliberately skip this to avoid CORS/network failures.
     *
     * @returns {Promise<string>} Public key (e.g., "EOS6...")
     */
    async ensurePublicKey() {
        if (!this.session) throw new Error('No active session');
        if (this.publicKey) return this.publicKey;

        const accountName = this.session.actor.toString();
        const permission = this.session.permission.toString();
        this.publicKey = await this.fetchPublicKey(accountName, permission);
        return this.publicKey;
    }

    /**
     * Connect wallet (login)
     * @returns {Promise<Object>} Session information
     */
    async connect() {
        try {
            console.log('Initiating wallet connection...');
            await this._ensureSessionKit();
            const response = await this.sessionKit.login();

            if (response && response.session) {
                this.session = response.session;

                const accountName = this.session.actor.toString();
                const permission = this.session.permission.toString();
                const chainId = this.session.chain.id.toString();

                // Reject owner permission — only active should be used.
                if (permission === 'owner') {
                    try { await this.sessionKit.logout(this.session); } catch (_) {}
                    this.session = null;
                    throw new Error(
                        "Please connect using the 'active' permission (e.g., " +
                        accountName + "@active). Owner permission is not allowed."
                    );
                }

                // Do NOT block login on browser-side RPC calls (CORS/network).
                // Fetch lazily via ensurePublicKey() only when a flow truly requires it.
                this.publicKey = null;

                const accountInfo = {
                    accountName,
                    permission,
                    chainId,
                    publicKey: this.publicKey
                };

                console.log('Wallet connected:', accountInfo);
                this.emit('onConnect', accountInfo);

                return accountInfo;
            }
        } catch (error) {
            console.error('Wallet connection failed:', error);
            this.emit('onError', error);
            throw error;
        }
    }

    /**
     * Disconnect wallet (logout)
     */
    async disconnect() {
        try {
            if (this.session) {
                await this._ensureSessionKit();
                await this.sessionKit.logout(this.session);
                this.session = null;
                this.publicKey = null;
                console.log('Wallet disconnected');
                this.emit('onDisconnect');
            }
        } catch (error) {
            console.error('Wallet disconnection failed:', error);
            this.emit('onError', error);
        }
    }

    /**
     * Restore session from storage
     * @returns {Promise<Object|null>} Session information if restored
     */
    async restore() {
        // Nothing stored means nobody to restore, and asking WharfKit would
        // mean fetching it to be told so. This is the branch almost every
        // visit takes.
        if (!hasStoredSession()) {
            console.log('No stored session; skipping wallet restore');
            return null;
        }

        try {
            console.log('Attempting to restore session...');
            await this._ensureSessionKit();
            const response = await this.sessionKit.restore();

            if (response) {
                this.session = response;

                const accountName = this.session.actor.toString();
                const permission = this.session.permission.toString();
                const chainId = this.session.chain.id.toString();

                // Reject owner permission — clear the restored session and bail out.
                if (permission === 'owner') {
                    try { await this.sessionKit.logout(this.session); } catch (_) {}
                    this.session = null;
                    console.warn(
                        `Restored session ${accountName}@owner rejected — owner permission is not allowed.`
                    );
                    return null;
                }

                // Do NOT block restore on browser-side RPC calls (CORS/network).
                // Fetch lazily via ensurePublicKey() only when a flow truly requires it.
                this.publicKey = null;

                const accountInfo = {
                    accountName,
                    permission,
                    chainId,
                    publicKey: this.publicKey
                };

                console.log('Session restored:', accountInfo);
                this.emit('onConnect', accountInfo);

                return accountInfo;
            }

            console.log('No session to restore');
            return null;
        } catch (error) {
            console.error('Session restoration failed:', error);
            return null;
        }
    }

    /**
     * Get current session information
     * @returns {Object|null} Session information or null if not connected
     */
    /**
     * Make a passkey on this device for an account.
     *
     * The browser half of enrolment, and only that half. The key this returns
     * authorises nothing until it is added to the account's permission on
     * chain, which is an `updateauth` somebody else has to sign — the
     * account's existing key, or the account creation that mints it. Doing the
     * two halves separately is deliberate: the chain half differs completely
     * between "I already have an Anchor account" and "make me an account", and
     * the browser half is identical in both.
     *
     * The credential is bound to this site's domain and cannot be moved to
     * another one. That is the phishing resistance; it also means a passkey
     * enrolled against a development origin is a development passkey forever.
     *
     * @param {string} accountName - the account this passkey will sign for
     * @returns {Promise<{publicKey: string, credentialId: string}>}
     *   the key to put on chain, and the credential that will produce its
     *   signatures
     */
    async enrolPasskey(accountName) {
        const { enrolPasskey: enrol, passkeysSupported } = await import('./passkey.js');

        if (!passkeysSupported()) {
            throw new Error('This browser cannot create passkeys');
        }
        if (!accountName) {
            throw new Error('A passkey has to be enrolled against an account name');
        }

        const { publicKey, credentialId } = await enrol({
            accountName,
            appName: this.config.appName,
        });

        return { publicKey: String(publicKey), credentialId };
    }

    getSessionInfo() {
        if (!this.session) {
            return null;
        }

        return {
            accountName: this.session.actor.toString(),
            permission: this.session.permission.toString(),
            chainId: this.session.chain.id.toString(),
            publicKey: this.publicKey  // Real public key from blockchain
        };
    }

    /**
     * Check if wallet is connected
     * @returns {boolean}
     */
    isConnected() {
        return this.session !== null;
    }

    /**
     * Get the active session for transactions
     * @returns {Session|null}
     */
    getSession() {
        return this.session;
    }

    /**
     * Perform a transaction
     * @param {Object|Array<Object>} actionsOrAction - Single action or array of actions
     * @returns {Promise<Object>} Transaction result
     */
    async transact(actionsOrAction) {
        if (!this.session) {
            throw new Error('No active session. Please connect your wallet first.');
        }

        // Normalize to array — WharfKit expects { actions: [...] }
        const actions = Array.isArray(actionsOrAction)
            ? actionsOrAction
            : [actionsOrAction];

        try {
            console.log('Transact:', {
                actionCount: actions.length,
                account: actions[0]?.account,
                name: actions[0]?.name,
                actor: actions[0]?.authorization?.[0]?.actor
            });

            // Conditionally provide ABI based on USE_LOCAL_ABI flag
            // Production: WharfKit fetches ABI from deployed contract (no abiProvider)
            // Dev/Test: Use local ABI fallback for resilience
            // WharfKit's abiProvider.getAbi() must return the same shape as
            // the chain's /v1/chain/get_abi response: { account_name, abi }.
            // Returning the raw ABI blob causes "Read past end of buffer" errors.
            const transactOptions = this.config.useLocalAbi
                ? {
                    abiProvider: {
                        getAbi: async (account) => {
                            const accountStr = typeof account === 'string'
                                ? account : String(account);
                            if (accountStr === this.config.contractAccount) {
                                return {
                                    account_name: accountStr,
                                    abi: POLARIS_ABI
                                };
                            }
                            return null;
                        }
                    }
                }
                : {}; // No abiProvider - WharfKit fetches from chain

            const result = await this.session.transact({ actions }, transactOptions);

            console.log('Transaction successful:', result);
            return result;
        } catch (error) {
            console.error('Transaction failed:', error);
            this.emit('onError', error);
            throw error;
        }
    }

    /**
     * @deprecated signMessage is not supported by WharfKit Session objects.
     * Use the anchor-auth flow instead: store event without sig via
     * /api/events/store-for-anchor, then anchor on-chain via transact(),
     * then confirm via /api/events/confirm-anchor.
     *
     * @param {string} _message - Unused
     * @throws {Error} Always throws - method not supported
     */
    async signMessage(_message) {
        throw new Error(
            'signMessage is not supported by WharfKit sessions. ' +
            'Use the anchor-auth flow: store event without sig, ' +
            'then anchor on-chain via transact().'
        );
    }

    /**
     * Read rows from a contract table via the chain RPC
     * @param {Object} opts - get_table_rows parameters
     * @param {string} opts.code - Contract account
     * @param {string} opts.scope - Table scope
     * @param {string} opts.table - Table name
     * @param {number} [opts.limit=200] - Max rows
     * @param {string} [opts.lower_bound]
     * @param {string} [opts.upper_bound]
     * @param {string} [opts.index_position]
     * @param {string} [opts.key_type]
     * @param {boolean} [opts.reverse=false]
     * @returns {Promise<Object>} { rows, more, next_key }
     */
    async getTableRows({ code, scope, table, limit = 200, lower_bound, upper_bound, index_position, key_type, reverse = false }) {
        const body = {
            json: true,
            code,
            scope,
            table,
            limit,
            reverse
        };
        if (lower_bound !== undefined) body.lower_bound = lower_bound;
        if (upper_bound !== undefined) body.upper_bound = upper_bound;
        if (index_position !== undefined) body.index_position = index_position;
        if (key_type !== undefined) body.key_type = key_type;

        const resp = await fetch(`${this.config.rpcUrl}/v1/chain/get_table_rows`, {
            method: 'POST',
            headers: { 'Content-Type': 'application/json' },
            body: JSON.stringify(body)
        });
        if (!resp.ok) throw new Error(`get_table_rows failed: ${resp.status} ${resp.statusText}`);
        return await resp.json();
    }

    /**
     * Add event listener
     * @param {string} event - Event name (onConnect, onDisconnect, onError)
     * @param {Function} callback - Callback function
     */
    on(event, callback) {
        if (this.listeners[event]) {
            this.listeners[event].push(callback);
        }
    }

    /**
     * Remove event listener
     * @param {string} event - Event name
     * @param {Function} callback - Callback function
     */
    off(event, callback) {
        if (this.listeners[event]) {
            this.listeners[event] = this.listeners[event].filter(cb => cb !== callback);
        }
    }

    /**
     * Emit event to listeners
     * @param {string} event - Event name
     * @param {*} data - Event data
     */
    emit(event, data) {
        if (this.listeners[event]) {
            this.listeners[event].forEach(callback => callback(data));
        }
    }
}

// Export singleton instance
// No singleton here, deliberately. One used to be constructed at module
// scope, and nothing imported it — index.html builds its own. So importing
// the class built a second WalletManager, and its constructor builds a
// SessionKit with a WebRenderer and the whole wallet plugin set: the 900kB
// chunk instantiated twice on a page where one is used.
