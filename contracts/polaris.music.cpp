/**
 * @file polaris.music.cpp
 * @brief Antelope smart contract for the Polaris Music Registry
 *
 * This contract handles on-chain anchoring of music data events, voting with
 * Fractally Respect weights, stake management, and reward distribution.
 *
 * Key Features:
 * - Event anchoring with SHA256 hashes
 * - Respect-weighted voting from Fractally integration
 * - Token staking on music entities (Groups, Persons, etc.)
 * - Logarithmic emission curve for rewards
 * - Attestation system for high-value submissions
 *
 * @author Polaris Music Registry Team
 * @version 1.0.0
 * @date 2025-12-05
 */

#include <eosio/eosio.hpp>
#include <eosio/asset.hpp>
#include <eosio/crypto.hpp>
#include <eosio/singleton.hpp>
#include <eosio/system.hpp>
#include <eosio/action.hpp>
#include <cmath>
#include <limits>

using namespace eosio;

/**
 * @brief Main Polaris Music Registry contract
 *
 * Manages the on-chain anchoring system for the decentralized music registry.
 * All actual music data is stored off-chain (IPFS/S3), with only hashes and
 * metadata stored on-chain for efficiency and immutability.
 */
class [[eosio::contract("polaris.music")]] polaris : public contract {
public:
    using contract::contract;

    // ============ CORE ANCHORING ACTIONS ============

    /**
     * @brief Anchor an off-chain event on-chain
     *
     * This is the main entry point for all data submissions. The full event
     * data is stored off-chain, and only its SHA256 hash is anchored here.
     *
     * @param author - The blockchain account submitting the event
     * @param type - Event type code:
     *   21 = CREATE_RELEASE_BUNDLE (full release with groups, tracks)
     *   22 = MINT_ENTITY (create canonical entity with stable ID)
     *   23 = RESOLVE_ID (map provisional/external ID to canonical)
     *   30 = ADD_CLAIM (add data to existing entity)
     *   31 = EDIT_CLAIM (modify existing data)
     *   40 = VOTE (vote on a submission)
     *   41 = LIKE (like a node in the graph)
     *   42 = DISCUSS (comment on an entity)
     *   50 = FINALIZE (finalize voting and distribute rewards)
     *   60 = MERGE_ENTITY (merge duplicate entities, preserving provenance)
     * @param hash - SHA256 hash of the canonical off-chain event body
     * @param event_cid - IPFS CIDv1 of the full event JSON (for retrieval)
     * @param parent - Optional parent event hash for threading (discussions)
     * @param ts - Unix timestamp when event was created off-chain
     * @param tags - Searchable tags for discovery (e.g., ["rock", "1970s"])
     */
    ACTION put(name author, uint8_t type, checksum256 hash, std::string event_cid,
               std::optional<checksum256> parent, uint32_t ts,
               std::vector<name> tags) {
        require_auth(author);

        // Check if contract is paused
        auto g = get_globals();
        check(!g.paused, "Contract is paused");

        // Validate inputs
        check(type >= MIN_EVENT_TYPE && type <= MAX_EVENT_TYPE, "Invalid event type");
        check(ts >= MIN_VALID_TIMESTAMP, "Timestamp too far in past (minimum 2023-01-01)");
        check(!event_cid.empty(), "Event CID is required");
        check(event_cid.length() < 200, "Event CID too long (max 200 chars)");
        check(tags.size() <= 10, "Too many tags (max 10)");

        // Validate each tag format and length
        for (const auto& tag : tags) {
            check(tag.length() >= 3, "Tag too short (minimum 3 characters): " + tag.to_string());
            check(tag.length() <= 12, "Tag too long (maximum 12 characters): " + tag.to_string());
            // Note: Antelope name type already validates format (a-z, 1-5, dots only)
        }

        // Prevent duplicate hashes
        anchors_table anchors(get_self(), get_self().value);
        auto hash_idx = anchors.get_index<"byhash"_n>();
        check(hash_idx.find(hash) == hash_idx.end(), "Event hash already exists");

        // Types outside the content range are not anchored (see below), so a
        // reply to one has no row to point at. Threading is resolved off-chain
        // from the action traces, which carry `parent` verbatim; validating it
        // here would make a reply-to-a-comment impossible while proving nothing
        // a dangling-parent check in the indexer cannot prove better.
        const bool anchored = (type >= MIN_CONTENT_TYPE && type <= MAX_CONTENT_TYPE);

        if(parent.has_value() && anchored) {
            auto parent_itr = hash_idx.find(parent.value());
            check(parent_itr != hash_idx.end(), "Parent event not found");
        }

        // Get current blockchain time for expiry calculation
        uint32_t current_time = current_time_point().sec_since_epoch();
        check(ts <= current_time + 300, "Timestamp too far in future (max 5 min)");

        // No voting window yet. It opens at the first vote — see vote() and
        // window_shut(). A submission nobody has read is not running out of
        // time, and under the old rule it was: the window ran from here, the
        // backstop shut it thirty days later whatever the turnout, and a
        // submission nobody judged finalized as REJECTED. Its escrow was then
        // split between down-voters (none) and stakers (possibly none), which
        // minted tokens into the contract that no action could ever move.

        // Store the anchor on-chain
        uint64_t anchor_id = anchors.available_primary_key();

        // Capture submission-time x BEFORE incrementing (for escrow-based emission)
        uint64_t submission_x = g.x;

        // Calculate emission at submission time using submission_x
        uint64_t multiplier = get_multiplier(type);
        uint64_t mint = 0;

        if (type >= MIN_CONTENT_TYPE && type <= MAX_CONTENT_TYPE && multiplier > 0) {
            double x = static_cast<double>(submission_x);

            if (x >= 1.0) {
                // Calculate emission using logarithmic curve: g(x) = m * ln(x) / x
                double g_raw = multiplier * std::log(x) / x;
                double total_with_carry = g_raw + g.carry;

                // Prevent overflow when casting to uint64_t
                constexpr double MAX_MINT = 10000000000000000.0; // 1 trillion * 10000
                if(total_with_carry > MAX_MINT) {
                    total_with_carry = MAX_MINT;
                }

                mint = static_cast<uint64_t>(total_with_carry);
                g.carry = total_with_carry - mint;
            }
        }

        // Mint tokens to contract (escrow) if emission > 0
        if (mint > 0) {
            issue_tokens(get_self(), mint, "Escrow for anchor " + std::to_string(anchor_id));
        }

        // Only content types get a row.
        //
        // These two writes used to happen for every accepted type — ~552 bytes
        // for the anchor and ~336 for the tally, billed to the author. For a
        // vote, a like or a comment (types 40-42) that bought nothing: they
        // cannot mint, they do not advance g.x, and nobody votes on a comment,
        // so the tally read 0/0/0/0 for as long as the row existed. Freeing it
        // took a finalize() and a reclaim() — two more transactions per comment.
        //
        // The rows exist to serve curation: finalize() reads the tally to decide
        // whether to award or redistribute, and reclaim() erases both once that
        // is settled. A type with no escrow and no vote has nothing for either
        // to do.
        //
        // Everything an indexer needs is in the action trace regardless —
        // author, type, hash, event_cid, parent, ts and tags are all `put`
        // arguments, which is how the substreams module reads them already.
        if (anchored) {
            // One decision for both rows. ram_payer_for counts them as
            // outstanding as it answers, so it is asked once and the answer
            // used twice — see the helper for why a half-sponsored submission
            // is not a thing that should be able to happen.
            name row_payer = ram_payer_for(author, 2);

            anchors.emplace(row_payer, [&](auto& a) {
                a.id = anchor_id;
                a.author = author;
                a.type = type;
                a.hash = hash;
                a.event_cid = event_cid;
                a.parent = parent;
                a.ts = ts;
                a.tags = tags;
                a.expires_at = 0;   // opened by the first vote
                a.finalized = false;
                a.escrowed_amount = mint;
                a.submission_x = submission_x;
            });

            // Initialize zeroed tally row for this anchor
            votetally_table tallies(get_self(), get_self().value);
            tallies.emplace(row_payer, [&](auto& t) {
                t.anchor_id = anchor_id;
                t.tx_hash = hash;
                t.up_weight = 0;
                t.down_weight = 0;
                t.up_voter_count = 0;
                t.down_voter_count = 0;
                t.updated_at = current_time_point();
            });

            if (row_payer == author) {
                // Over the cap and going ahead anyway. Record it, so reclaim
                // does not hand these rows back to a sponsorship that never
                // paid for them. Billed to the author, who chose this.
                self_paid_table selfpaid(get_self(), get_self().value);
                selfpaid.emplace(author, [&](auto& sp) {
                    sp.anchor_id = anchor_id;
                });
            }
        }

        // NOW increment global submission counter AFTER capturing submission_x
        // Only increment for content submissions, not votes/likes/discussions
        if (anchored) {
            g.x += 1; // Global submission number
        }

        globals_singleton globals(get_self(), get_self().value);
        globals.set(g, get_self());

        // Emit event for off-chain indexers. An unanchored type has no anchor,
        // so it reports 0 rather than an id that was never allocated — two
        // comments in one block would otherwise claim the same one.
        emit_anchor_event(author, type, hash, anchored ? anchor_id : 0, submission_x);
    }

    /**
     * @brief Attest to the validity of a submission
     *
     * High-value submissions (like release bundles) require attestation from
     * trusted community members before they can be finalized.
     *
     * @param attestor - Account providing attestation (must be authorized)
     * @param tx_hash - Hash of the event being attested
     * @param confirmed_type - Event type being confirmed (must match)
     */
    ACTION attest(name attestor, checksum256 tx_hash, uint8_t confirmed_type) {
        require_auth(attestor);

        // Verify attestor is authorized
        check(is_authorized_attestor(attestor), "Not an authorized attestor");

        // Verify the anchor exists
        anchors_table anchors(get_self(), get_self().value);
        auto hash_idx = anchors.get_index<"byhash"_n>();
        auto anchor_itr = hash_idx.find(tx_hash);
        check(anchor_itr != hash_idx.end(), "Anchor not found");
        check(anchor_itr->type == confirmed_type, "Event type mismatch");
        check(!anchor_itr->finalized, "Already finalized");

        // Deliberately writes no row.
        //
        // The attestations table was written on every call and read by nothing.
        // Its only would-be consumer, requires_attestation(), returns false
        // unconditionally, so no code path ever consulted it — ~321 bytes per
        // attestation, billed to the attestor, accumulating forever with no
        // cleanup.
        //
        // The action still executes and still emits a trace, which is the
        // permanent record: the indexer reads action traces, not tables. If
        // finalization ever needs to gate on attestations, the count belongs in
        // votetally (already read by finalize) rather than in a table nobody
        // queries.
        //
        // The table declaration stays so existing rows remain erasable — a
        // multi_index that is no longer declared cannot be reached to erase,
        // and dropping the declaration would strand its rows in RAM forever.
    }

    /**
     * @brief Like a node on the graph with path tracking
     *
     * Likes track the path taken through the graph to reach the liked entity.
     * This data helps understand how users discover music and navigate relationships.
     *
     * @param account - Account doing the liking (must be authorized)
     * @param node_id - SHA256 identifier of entity being liked
     * @param node_path - The path through the graph to reach this node
     */
    ACTION like(name account, checksum256 node_id, std::vector<checksum256> node_path) {
        require_auth(account);

        check(node_path.size() > 0, "Path must contain at least one node");
        check(node_path.size() <= 20, "Path too long (max 20 nodes)");
        check(node_path.back() == node_id, "Path must end at liked node");

        // Deliberately writes no rows.
        //
        // Liking mints nothing and gates nothing: no contract action ever read
        // the likes or likeagg tables except like() and unlike() themselves,
        // checking whether they had already written. That check is the only
        // thing the storage bought, and it cost ~410 bytes per like plus 108
        // for each account's first — the discovery path alone is up to 640 of
        // it, and the code says outright that it exists "to understand how
        // users discover music", which is analytics, not consensus.
        //
        // Everything is in the trace: account, node_id and the full path are
        // all action arguments, already decoded by the substreams module. The
        // liked/unliked state is a fold over like and unlike actions:
        //
        //   - an identical repeat (same node, same path) reads as like then
        //     unlike, so the node ends unliked;
        //   - a like with a different path leaves the node liked and records
        //     the new path;
        //   - the frontend gates the button, sending unlike when the node is
        //     already liked, so the common case is explicit rather than
        //     inferred.
        //
        // The validation above stays: a malformed path should fail at the point
        // of signing rather than be discovered by an indexer later.
        //
        // The table declarations stay so existing rows remain erasable — an
        // undeclared multi_index cannot be reached to erase, which would strand
        // its rows in RAM permanently.
    }

    /**
     * @brief Unlike a previously liked node
     *
     * @param account - Account removing the like
     * @param node_id - Node being unliked
     */
    ACTION unlike(name account, checksum256 node_id) {
        require_auth(account);

        // A missing row is now the normal case, not an error: like() stopped
        // writing one. This used to check() and fail, which after that change
        // would have rejected every unlike and broken the toggle outright.
        //
        // It still erases when a row IS present, which is how likes recorded
        // before that change get cleaned up — the only path that can reach
        // them, since the tables are scoped per account and the TESTNET-only
        // clear() explicitly cannot reach per-account scopes.
        likes_table likes(get_self(), account.value);
        auto likes_by_node = likes.get_index<"bynode"_n>();
        auto itr = likes_by_node.find(node_id);
        if (itr != likes_by_node.end()) {
            likes.erase(likes.iterator_to(*itr));
        }

        likeagg_table aggregates(get_self(), get_self().value);
        auto agg_by_node = aggregates.get_index<"bynode"_n>();
        auto agg_itr = agg_by_node.find(node_id);

        if (agg_itr != agg_by_node.end()) {
            auto agg_pk_itr = aggregates.iterator_to(*agg_itr);
            aggregates.modify(agg_pk_itr, account, [&](auto& a) {
                if (a.like_count > 0) {
                    a.like_count -= 1;
                }
            });

            // Remove aggregate if count reaches zero
            if (agg_itr->like_count == 0) {
                aggregates.erase(aggregates.iterator_to(*agg_itr));
            }
        }
    }

    // ============ FRACTALLY INTEGRATION ============

    /**
     * @brief Update Respect values from Fractally elections
     *
     * Called weekly by the Fractally oracle after consensus rounds complete.
     * Respect values determine voting weight in the Polaris system.
     *
     * @param respect_data - Array of account:respect pairs from latest election
     * @param election_round - Fractally round number for verification
     */
    ACTION updrespect(std::vector<std::pair<name, uint32_t>> respect_data,
                         uint64_t election_round) {
        // Only Fractally contract or designated oracle can update
        require_auth(get_fractally_oracle());

        check(respect_data.size() > 0, "Empty respect data");
        check(respect_data.size() <= 1000, "Too many updates in one transaction");

        // Validate election round is incrementing (prevents replaying old data)
        globals_singleton globals(get_self(), get_self().value);
        auto g = get_globals();
        check(election_round > g.round, "Election round must increment (prevents stale data)");

        respect_table respect(get_self(), get_self().value);

        for (const auto& item : respect_data) {
            name account = item.first;
            uint32_t respect_value = item.second;

            check(respect_value > 0, "Respect must be positive");
            check(respect_value <= 1000, "Respect value too high (max 1000)");
            auto itr = respect.find(account.value);

            if (itr == respect.end()) {
                // New member receiving Respect
                respect.emplace(get_self(), [account, respect_value, election_round](auto& r) {
                    r.account = account;
                    r.respect = respect_value;
                    r.round = election_round;
                    r.updated_at = current_time_point();
                });
            } else {
                // Update existing Respect
                respect.modify(itr, get_self(), [respect_value, election_round](auto& r) {
                    r.respect = respect_value;
                    r.round = election_round;
                    r.updated_at = current_time_point();
                });
            }
        }


        // Update global round after successful processing
        g.round = election_round;
        globals.set(g, get_self());
    }

    /**
     * @brief Set the authorized Fractally oracle account
     *
     * @param oracle - Account authorized to update Respect values
     */
    ACTION setoracle(name oracle) {
        require_auth(get_self());

        globals_singleton globals(get_self(), get_self().value);
        auto g = get_globals();
        g.fractally_oracle = oracle;
        globals.set(g, get_self());
    }

    /**
     * @brief Set council account for attestation privileges
     *
     * Allows contract authority to designate a council account (e.g., council.pol on mainnet,
     * or a custom governance account on testnets). Set to empty name to disable.
     *
     * @param council - Account name for council attestor (or empty to disable)
     */
    ACTION setcouncil(name council) {
        require_auth(get_self());

        globals_singleton globals(get_self(), get_self().value);
        auto g = get_globals();
        g.council_account = council;
        globals.set(g, get_self());
    }

    /**
     * @brief Set governance parameters
     *
     * Allows contract authority to adjust governance parameters without redeployment.
     * All parameters use basis points (10000 = 100%) or absolute values as documented.
     *
     * @param approval_threshold_bp - Approval threshold in basis points (9000 = 90%)
     * @param max_vote_weight - Maximum Respect weight cap for voting
     * @param attestor_respect_threshold - Minimum Respect required to be attestor
     */
    ACTION setparams(uint64_t approval_threshold_bp,
                     uint32_t max_vote_weight,
                     uint32_t attestor_respect_threshold) {
        require_auth(get_self());

        // Validation with sanity checks for reasonable governance
        check(approval_threshold_bp > 0 && approval_threshold_bp <= 10000,
              "Approval threshold must be 1-10000 basis points (0.01%-100%)");

        // Sanity check: Warn about extreme thresholds
        // Below 50% makes most submissions pass, above 95% makes most fail
        check(approval_threshold_bp >= 5000 && approval_threshold_bp <= 9500,
              "Approval threshold should be 50%-95% (5000-9500 bp) for effective governance");

        check(max_vote_weight > 0 && max_vote_weight <= 10000,
              "Max vote weight must be 1-10000");
        check(attestor_respect_threshold > 0 && attestor_respect_threshold <= 1000,
              "Attestor Respect threshold must be 1-1000");

        globals_singleton globals(get_self(), get_self().value);
        auto g = get_globals();
        g.approval_threshold_bp = approval_threshold_bp;
        g.max_vote_weight = max_vote_weight;
        g.attestor_respect_threshold = attestor_respect_threshold;
        globals.set(g, get_self());
    }

    /**
     * @brief Set the sponsored-node lottery parameters
     *
     * @param base_weight - Chunks per eligible node before stake. 0 is legal
     *                      and means only staked nodes can be drawn, which is
     *                      a deliberate policy choice rather than the default.
     * @param period_blocks - Blocks per draw period (172800 = 24h)
     * @param seed_delay_blocks - Blocks between the stake snapshot and the seed
     */
    ACTION setlottery(uint64_t base_weight,
                      uint32_t period_blocks,
                      uint32_t seed_delay_blocks) {
        require_auth(get_self());

        // An overflowing base weight would swamp every stake and make the draw
        // uniform without looking like it had.
        check(base_weight <= 1000000, "Base weight must be 0-1000000");

        // 120 blocks is a minute; 5184000 is thirty days. Outside that the
        // front page either churns faster than anyone notices or stops
        // changing.
        check(period_blocks >= 120 && period_blocks <= 5184000,
              "Period must be 120-5184000 blocks (1 minute to 30 days)");

        // The invariant that keeps the draw honest AND well-defined. At zero
        // the seed block is the snapshot block, so the seed is known at the
        // instant stakes are fixed and can be staked against. At or beyond
        // period_blocks the seed falls in the next period, and two periods
        // would draw from the same seed.
        check(seed_delay_blocks >= 1, "Seed delay must be at least 1 block, or the seed is knowable when stakes are fixed");
        check(seed_delay_blocks < period_blocks, "Seed delay must fall inside the period");

        lottery_singleton lottery(get_self(), get_self().value);
        auto l = lottery.get_or_default(lottery_config{});
        l.base_weight = base_weight;
        l.period_blocks = period_blocks;
        l.seed_delay_blocks = seed_delay_blocks;
        lottery.set(l, get_self());
    }

    /**
     * @brief Set how much RAM the contract buys on a newcomer's behalf
     *
     * See the ram_policy table for what this is for and why the cap counts
     * rows open now rather than rows ever granted. Tunable without a redeploy
     * because the right numbers depend on the RAM price and on how much of it
     * has actually been bought, neither of which the contract can see.
     *
     * Leaves rows_outstanding alone: that is a measurement of what is open
     * right now, not a setting, and writing to it would make the ceiling
     * describe something other than reality.
     *
     * @param enabled           Whether to sponsor anything at all
     * @param rows_per_account  Rows the contract holds open per account at once
     * @param max_total_rows    Ceiling on rows open across all accounts
     */
    ACTION setrampolicy(bool enabled, uint32_t rows_per_account, uint64_t max_total_rows) {
        require_auth(get_self());

        // A submission is two rows, so an odd allowance always strands one.
        // Not an error — a deliberate 1 is a sensible "votes only" setting —
        // but 2,000 rows per account is somebody meaning 20 and leaning on the
        // zero key, and a contract that cannot read its own RAM balance has no
        // second chance to notice.
        check(rows_per_account <= 1000, "rows_per_account must be 0-1000");

        ram_policy_singleton policy_table(get_self(), get_self().value);
        auto policy = policy_table.get_or_default(ram_policy{});

        // Lowering the ceiling below what is already open is allowed and is
        // how sponsorship is wound down: it stops new grants without clawing
        // back rows that exist and are in use. They come back as they are
        // reclaimed.
        policy.enabled = enabled;
        policy.rows_per_account = rows_per_account;
        policy.max_total_rows = max_total_rows;
        policy_table.set(policy, get_self());
    }

    /**
     * @brief Set voting window durations for different event types
     *
     * Allows tuning review periods without contract redeployment.
     *
     * @param release - Voting window for CREATE_RELEASE_BUNDLE (in seconds)
     * @param mint - Voting window for MINT_ENTITY (in seconds)
     * @param resolve - Voting window for RESOLVE_ID (in seconds)
     * @param claim - Voting window for ADD_CLAIM/EDIT_CLAIM (in seconds)
     * @param merge - Voting window for MERGE_ENTITY (in seconds)
     * @param default_window - Default voting window for other types (in seconds)
     */
    ACTION setvwindows(uint32_t release, uint32_t mint, uint32_t resolve,
                          uint32_t claim, uint32_t merge, uint32_t default_window) {
        require_auth(get_self());

        // Validation: reasonable time ranges (1 hour to 30 days)
        const uint32_t MIN_WINDOW = 3600;        // 1 hour
        const uint32_t MAX_WINDOW = 2592000;     // 30 days

        check(release >= MIN_WINDOW && release <= MAX_WINDOW, "Release window out of range (1h - 30d)");
        check(mint >= MIN_WINDOW && mint <= MAX_WINDOW, "Mint window out of range (1h - 30d)");
        check(resolve >= MIN_WINDOW && resolve <= MAX_WINDOW, "Resolve window out of range (1h - 30d)");
        check(claim >= MIN_WINDOW && claim <= MAX_WINDOW, "Claim window out of range (1h - 30d)");
        check(merge >= MIN_WINDOW && merge <= MAX_WINDOW, "Merge window out of range (1h - 30d)");
        check(default_window >= MIN_WINDOW && default_window <= MAX_WINDOW, "Default window out of range (1h - 30d)");

        globals_singleton globals(get_self(), get_self().value);
        auto g = get_globals();

        g.vote_window_release = release;
        g.vote_window_mint = mint;
        g.vote_window_resolve = resolve;
        g.vote_window_claim = claim;
        g.vote_window_merge = merge;
        g.vote_window_default = default_window;

        globals.set(g, get_self());
    }

    /**
     * @brief Set emission multipliers for different event types
     *
     * Allows tuning reward economics without contract redeployment.
     *
     * @param release - Multiplier for CREATE_RELEASE_BUNDLE
     * @param mint - Multiplier for MINT_ENTITY
     * @param resolve - Multiplier for RESOLVE_ID
     * @param add_claim - Multiplier for ADD_CLAIM
     * @param edit_claim - Multiplier for EDIT_CLAIM
     * @param merge - Multiplier for MERGE_ENTITY
     */
    ACTION setmults(uint64_t release, uint64_t mint, uint64_t resolve,
                          uint64_t add_claim, uint64_t edit_claim, uint64_t merge) {
        require_auth(get_self());

        globals_singleton globals(get_self(), get_self().value);
        auto g = get_globals();

        // Cap = 10,000 tokens worth of atomic units (precision-aware)
        // At precision=4: 10000 * 10^4 = 100,000,000 (same as before)
        // At precision=8: 10000 * 10^8 = 1,000,000,000,000
        uint64_t atomic_per_token = 1;
        for (uint8_t i = 0; i < g.token_symbol.precision(); ++i) {
            atomic_per_token *= 10;
        }
        const uint64_t MAX_MULTIPLIER = 10000 * atomic_per_token;
        const std::string cap_msg = "Multiplier too high (max 10,000 tokens-worth: " +
                                    std::to_string(MAX_MULTIPLIER) + ")";

        check(release <= MAX_MULTIPLIER, "Release: " + cap_msg);
        check(mint <= MAX_MULTIPLIER, "Mint: " + cap_msg);
        check(resolve <= MAX_MULTIPLIER, "Resolve: " + cap_msg);
        check(add_claim <= MAX_MULTIPLIER, "Add claim: " + cap_msg);
        check(edit_claim <= MAX_MULTIPLIER, "Edit claim: " + cap_msg);
        check(merge <= MAX_MULTIPLIER, "Merge: " + cap_msg);

        g.multiplier_release = release;
        g.multiplier_mint = mint;
        g.multiplier_resolve = resolve;
        g.multiplier_add_claim = add_claim;
        g.multiplier_edit_claim = edit_claim;
        g.multiplier_merge = merge;

        globals.set(g, get_self());
    }

    /**
     * @brief Set distribution ratios for approved and rejected submissions
     *
     * Allows tuning reward distribution without contract redeployment.
     * All ratios are in basis points (10000 = 100%).
     *
     * Voters receive equal shares (not weighted by Respect).
     *
     * @param approved_author_pct - % to author if approved (default: 5000 = 50%)
     * @param approved_voters_pct - % to YES voters if approved, distributed equally (default: 5000 = 50%)
     * @param approved_stakers_pct - % to stakers if approved (default: 0 = 0%, typically unused)
     * @param rejected_voters_pct - % to NO voters if rejected, distributed equally (default: 5000 = 50%)
     * @param rejected_stakers_pct - % to stakers if rejected (default: 5000 = 50%)
     */
    ACTION setdistr(
        uint64_t approved_author_pct,
        uint64_t approved_voters_pct,
        uint64_t approved_stakers_pct,
        uint64_t rejected_voters_pct,
        uint64_t rejected_stakers_pct
    ) {
        require_auth(get_self());

        // Validate approved ratios sum to 10000 (100%)
        check(approved_author_pct + approved_voters_pct + approved_stakers_pct == 10000,
              "Approved distribution must sum to 100% (10000 basis points)");

        // Validate rejected ratios sum to 10000 (100%)
        check(rejected_voters_pct + rejected_stakers_pct == 10000,
              "Rejected distribution must sum to 100% (10000 basis points)");

        globals_singleton globals(get_self(), get_self().value);
        auto g = get_globals();

        g.approved_author_pct = approved_author_pct;
        g.approved_voters_pct = approved_voters_pct;
        g.approved_stakers_pct = approved_stakers_pct;
        g.rejected_voters_pct = rejected_voters_pct;
        g.rejected_stakers_pct = rejected_stakers_pct;

        globals.set(g, get_self());
    }

    /**
     * @brief Emergency pause all critical operations
     *
     * Halts put, vote, stake, and finalize actions during security incident.
     * Only contract authority can pause/unpause.
     */
    /**
     * @brief Spend escrow that was distributed to nobody.
     *
     * The counter without this action would be an audit of a dead end rather
     * than a fix for one. g.treasury accumulates the shares of rejected
     * submissions that had no recipient — most often the stakers' half when
     * nothing is staked — and this is the only way out.
     *
     * The tokens are already here: put() minted the escrow to get_self(), so
     * this transfers from the contract's own balance and reduces the counter
     * by the same amount. The two stay in step, which is the point: the
     * contract's balance decomposes into active escrow, pending_reward
     * obligations, and this.
     *
     * Authorized by the contract account, which is the account the tokens
     * belong to. Where a council is configured it can be given the
     * permission; that is a permissions decision, not a contract one.
     *
     * @param to - Recipient.
     * @param quantity - How much, in the configured symbol.
     * @param memo - Written to the transfer, and the only record of why.
     */
    ACTION spendtreas(name to, asset quantity, std::string memo) {
        require_auth(get_self());

        auto g = get_globals();
        check(!g.paused, "Contract is paused");
        check(is_account(to), "Recipient account does not exist");
        check(quantity.symbol == g.token_symbol, "Invalid token symbol");
        check(quantity.amount > 0, "Quantity must be positive");
        // The guard that keeps the counter honest. Without it this action
        // could spend active escrow — tokens owed to submissions that have
        // not finalized yet — and the balance would stop decomposing.
        //
        // Load-bearing here in a way it is not in the Solidity port. There,
        // `treasury -= amount` reverts of its own accord on underflow, so
        // the bound is enforced twice; uint64_t wraps silently, so removing
        // this check would turn an overspend into a treasury of roughly
        // 1.8e19 and hand away every token the contract holds.
        check(static_cast<uint64_t>(quantity.amount) <= g.treasury,
              "Amount exceeds unclaimed treasury");
        check(memo.size() <= 256, "Memo too long (max 256 chars)");

        globals_singleton globals(get_self(), get_self().value);
        g.treasury -= quantity.amount;
        globals.set(g, get_self());

        transfer_tokens(get_self(), to, quantity, memo);
    }

    ACTION pause() {
        require_auth(get_self());

        globals_singleton globals(get_self(), get_self().value);
        auto g = get_globals();
        check(!g.paused, "Contract already paused");

        g.paused = true;
        globals.set(g, get_self());
    }

    /**
     * @brief Unpause contract operations
     *
     * Resumes normal operations after emergency is resolved.
     */
    ACTION unpause() {
        require_auth(get_self());

        globals_singleton globals(get_self(), get_self().value);
        auto g = get_globals();
        check(g.paused, "Contract not paused");

        g.paused = false;
        globals.set(g, get_self());
    }

    // ============ VOTING WITH RESPECT WEIGHTS ============

    /**
     * @brief Vote on an anchored event with Respect-weighted influence
     *
     * Votes determine if submissions are accepted and receive rewards.
     * Vote weight is determined by the voter's Fractally Respect value.
     *
     * @param voter - Account casting the vote
     * @param tx_hash - Hash of the event being voted on
     * @param val - Vote value: +1 (approve), -1 (reject), 0 (unvote/neutral)
     */
    // `memo` is the curator's reason, and it is deliberately never stored.
    //
    // Curation is only auditable if a reviewer can see *why* something was
    // downvoted, but a string on every vote row would be the single largest
    // thing this contract keeps in RAM — and RAM is the ongoing cost. The action
    // trace is already permanent chain history, the substreams sink already
    // forwards every vote action, and the backend already projects those into
    // the graph. So the memo rides that path and the votes table stays exactly
    // the size it is. Same reasoning that stopped likes being stored.
    ACTION vote(name voter, checksum256 tx_hash, int8_t val, std::string memo) {
        require_auth(voter);
        check(val >= -1 && val <= 1, "Invalid vote value (must be -1, 0, or 1)");
        // Bandwidth and permanent history still cost something, even when RAM
        // does not. Optional, and accepted on any value including a clearing
        // vote — though note the off-chain projection deletes the edge a memo
        // would hang off when val == 0, so a withdrawal's reason survives in
        // chain history without appearing in the curation feed.
        check(memo.size() <= MAX_VOTE_MEMO, "Vote memo too long (max 280 chars)");

        // Check if contract is paused
        auto g = get_globals();
        check(!g.paused, "Contract is paused");

        // Verify the anchor exists and voting window is still open
        anchors_table anchors(get_self(), get_self().value);
        auto hash_idx = anchors.get_index<"byhash"_n>();
        auto anchor_itr = hash_idx.find(tx_hash);
        check(anchor_itr != hash_idx.end(), "Anchor not found");
        check(!anchor_itr->finalized, "Voting already finalized");

        // The window closes on quorum AND time, not time alone.
        //
        // Closing on the clock by itself meant a submission nobody got round to
        // reviewing was shut and then rejected on a technicality. Staying open
        // until enough people have actually looked is the point of a review
        // period. The backstop stops that becoming indefinite.
        votetally_table tallies(get_self(), get_self().value);
        auto tally_itr = tallies.find(anchor_itr->id);
        check(tally_itr != tallies.end(), "Vote tally not found for anchor");

        check(!window_shut(*anchor_itr, *tally_itr), "Voting window has closed");

        // This vote starts the clock, if it is the first. Checked above before
        // the tally moves, so the voter who opens the window is inside it.
        // same_payer: expires_at is fixed-width, so the row does not grow.
        if (anchor_itr->expires_at == 0) {
            hash_idx.modify(anchor_itr, same_payer, [&](auto& a) {
                a.expires_at = current_time_point().sec_since_epoch()
                               + get_vote_window(a.type);
            });
        }

        // Get voter's Respect for weight calculation
        respect_table respect(get_self(), get_self().value);
        auto respect_itr = respect.find(voter.value);
        uint32_t voter_respect = 1; // Default weight if no Respect

        if(respect_itr != respect.end()) {
            voter_respect = respect_itr->respect;
            if(voter_respect > g.max_vote_weight) {
                voter_respect = g.max_vote_weight;
            }
        }

        // Find existing vote for this voter+hash
        votes_table votes(get_self(), get_self().value);
        auto vote_idx = votes.get_index<"byvoterhash"_n>();
        uint128_t composite_key = combine_keys(voter.value, tx_hash);
        auto vote_itr = vote_idx.find(composite_key);

        bool has_old_vote = (vote_itr != vote_idx.end());

        // Remove old vote contribution from tally
        if(has_old_vote) {
            tally_remove_contribution(tallies, tally_itr, vote_itr->val, vote_itr->weight);
        }

        if(val == 0) {
            // Clear vote: erase row, tally already decremented above
            if(has_old_vote) {
                vote_idx.erase(vote_itr);
                ram_release(voter, 1);
            }
        } else {
            // Add or update vote row
            if(!has_old_vote) {
                votes.emplace(ram_payer_for(voter, 1), [&](auto& v) {
                    v.id = votes.available_primary_key();
                    v.tx_hash = tx_hash;
                    v.voter = voter;
                    v.val = val;
                    v.weight = voter_respect;
                    v.ts = current_time_point();
                });
            } else {
                // same_payer, not voter. modify() reassigns the payer for the
                // whole row, not just for any growth — so naming the voter
                // here would move a row the contract had paid for onto an
                // account that may have no RAM to receive it, turning a change
                // of mind into a failed transaction. The row keeps whoever
                // bought it.
                vote_idx.modify(vote_itr, same_payer, [&](auto& v) {
                    v.val = val;
                    v.weight = voter_respect;
                    v.ts = current_time_point();
                });
            }

            // Add new vote contribution to tally
            tally_add_contribution(tallies, tally_itr, val, voter_respect);
        }

        // Update tally timestamp
        tallies.modify(tally_itr, same_payer, [&](auto& t) {
            t.updated_at = current_time_point();
        });
    }

    /**
     * @brief Finalize voting and distribute rewards after window closes
     *
     * Uses logarithmic emission curve: g(x) = m * ln(x) / x
     * where x is the global submission number and m is the type multiplier.
     *
     * @param tx_hash - Hash of the event to finalize
     */
    ACTION finalize(checksum256 tx_hash) {
        // Anyone can call finalize after voting window closes

        // Check if contract is paused
        auto g = get_globals();
        check(!g.paused, "Contract is paused");

        anchors_table anchors(get_self(), get_self().value);
        auto hash_idx = anchors.get_index<"byhash"_n>();
        auto anchor_itr = hash_idx.find(tx_hash);
        check(anchor_itr != hash_idx.end(), "Anchor not found");
        check(!anchor_itr->finalized, "Already finalized");

        // Read aggregate tallies directly from on-chain tally table
        votetally_table tallies(get_self(), get_self().value);
        auto tally_itr = tallies.find(anchor_itr->id);
        check(tally_itr != tallies.end(), "Vote tally not found for anchor");

        // Finalizable once the window has genuinely closed — quorum AND time —
        // or once the backstop has passed. The tally read has to come first,
        // which is why the time check moved down here.
        //
        // Mirrors vote() exactly and deliberately: any gap between the two
        // would leave a submission either unvotable and unfinalizable, or open
        // to votes that arrive after the outcome is settled.
        check(window_shut(*anchor_itr, *tally_itr),
              "Voting window still open (needs the window to run AND quorum)");

        uint64_t up_votes = tally_itr->up_weight;
        uint64_t down_votes = tally_itr->down_weight;
        uint64_t total_votes = up_votes + down_votes;

        // Retrieve escrowed amount (tokens were minted at submission time)
        uint64_t escrowed_amount = anchor_itr->escrowed_amount;

        // Determine payout distribution based on approval threshold
        // Use integer basis points to avoid floating point comparison issues
        // Default: 9000 basis points = 90.00% approval required (configurable via setparams)
        //
        // Quorum is counted in distinct VOTERS, not vote weight: weight is
        // Respect-derived and one high-Respect account could otherwise satisfy
        // any weight-based threshold alone, which is the case this guards.
        //
        // Falling short of quorum takes the rejected path, so the author is not
        // paid. On a quiet network that is the common outcome — worth tuning
        // MIN_QUORUM_VOTERS to the size of the active curator pool.
        uint32_t voter_count = tally_itr->up_voter_count + tally_itr->down_voter_count;
        bool quorum_met = voter_count >= MIN_QUORUM_VOTERS;

        bool accepted = quorum_met
                        && (total_votes > 0)
                        && (up_votes * 10000 >= total_votes * g.approval_threshold_bp);

        // Distribute escrowed tokens based on outcome
        if(escrowed_amount > 0) {
            if(accepted) {
                distribute_rewards_approved(anchor_itr->author, tx_hash, escrowed_amount);
            } else {
                distribute_rewards_rejected(tx_hash, escrowed_amount, up_votes, down_votes);
            }
        }

        // Mark as finalized and zero out escrow
        hash_idx.modify(anchor_itr, same_payer, [&](auto& a) {
            a.finalized = true;
            a.escrowed_amount = 0;
        });
    }

    /**
     * @brief Release the RAM held by a finalized submission
     *
     * Once voting has closed and rewards are distributed, the votes, tally and
     * anchor rows serve no further on-chain purpose: the permanent record lives
     * off-chain in the graph and event store. Without this the chain accumulates
     * roughly 800 bytes per submission billed to its author, plus ~400 bytes per
     * vote billed to each voter, none of it ever released.
     *
     * Bounded, and separate from finalize(), because distribute_to_voters()
     * already makes three passes over the votes for a hash; erasing them in the
     * same transaction would risk exceeding the CPU limit on a well-voted
     * submission and make finalization impossible. Call repeatedly until the
     * anchor is gone.
     *
     * Permissionless by design. It only deletes rows belonging to an already
     * finalized anchor, and EOSIO refunds each row's RAM to whoever paid for it,
     * so a voter, the author, or a backend job can all drive cleanup and none of
     * them can take anything from anyone else.
     *
     * @param tx_hash  - Hash of the finalized event to clean up
     * @param max_rows - Maximum vote rows to erase in this call (1..MAX_RECLAIM_ROWS)
     */
    ACTION reclaim(checksum256 tx_hash, uint32_t max_rows) {
        check(max_rows > 0, "max_rows must be greater than zero");
        if (max_rows > MAX_RECLAIM_ROWS) max_rows = MAX_RECLAIM_ROWS;

        anchors_table anchors(get_self(), get_self().value);
        auto hash_idx = anchors.get_index<"byhash"_n>();
        auto anchor_itr = hash_idx.find(tx_hash);
        check(anchor_itr != hash_idx.end(), "Anchor not found");

        // The gate that makes this safe: while a vote is open its rows still
        // determine who gets paid, so nothing may be erased until finalize()
        // has run and the escrow is settled.
        check(anchor_itr->finalized, "Cannot reclaim before finalization");

        uint64_t anchor_id = anchor_itr->id;

        // Erase up to max_rows votes for this hash. erase() on a secondary
        // index returns an iterator to the next row, so the scan stays valid.
        votes_table votes(get_self(), get_self().value);
        auto vote_hash_idx = votes.get_index<"byhash"_n>();
        auto vote_itr = vote_hash_idx.lower_bound(tx_hash);

        uint32_t erased = 0;
        uint64_t freed = 0;
        while (vote_itr != vote_hash_idx.end() &&
               vote_itr->tx_hash == tx_hash &&
               erased < max_rows) {
            // Read the voter before the erase invalidates the row.
            name voter = vote_itr->voter;
            vote_itr = vote_hash_idx.erase(vote_itr);
            freed += ram_release_rows(voter, 1);
            ++erased;
        }
        ram_release_total(freed);

        bool votes_remain = (vote_itr != vote_hash_idx.end() && vote_itr->tx_hash == tx_hash);

        // Only drop the tally and anchor once every vote is gone — the anchor is
        // how a subsequent call finds this submission at all, so erasing it with
        // votes outstanding would strand them permanently.
        if (!votes_remain) {
            name author = anchor_itr->author;

            votetally_table tallies(get_self(), get_self().value);
            auto tally_itr = tallies.find(anchor_id);
            if (tally_itr != tallies.end()) {
                tallies.erase(tally_itr);
            }
            hash_idx.erase(anchor_itr);

            // Two rows have just gone. Whether they come back to the
            // sponsorship depends on who bought them, which only self_paid
            // knows — the chain records a row's payer but does not let a
            // contract read it.
            self_paid_table selfpaid(get_self(), get_self().value);
            auto marked = selfpaid.find(anchor_id);
            if (marked != selfpaid.end()) {
                // The author's own rows. Erasing the marker returns its bytes
                // to them along with the anchor and tally they paid for.
                selfpaid.erase(marked);
            } else {
                ram_release(author, 2);
            }
        }
    }

    // ============ STAKING ON GRAPH NODES ============

    /**
     * @brief Stake tokens on a Group, Person, or other node
     *
     * Staking shows support for an entity and affects reward distribution
     * for rejected submissions (helps curate quality).
     *
     * @param account - Account doing the staking
     * @param node_id - SHA256 identifier of entity being staked on
     * @param quantity - Amount of tokens to stake
     */
    ACTION stake(name account, checksum256 node_id, asset quantity) {
        require_auth(account);

        // Check if contract is paused
        auto g = get_globals();
        check(!g.paused, "Contract is paused");

        check(quantity.symbol == g.token_symbol, "Invalid token symbol");
        check(quantity.amount > 0, "Must stake positive amount");

        // Transfer tokens from account to contract
        transfer_tokens(account, get_self(), quantity,
                       "Stake on node " + checksum_to_hex(node_id).substr(0, 16));

        // Position tracking. This used to be written twice: once into `stakes`,
        // scoped per account, and again into `stakernodes` forty lines below —
        // the same {node_id, amount}, updated in lockstep, differing only by two
        // timestamps that nothing ever read. `stakes` cost ~336 bytes per open
        // position plus ~108 for each account's first, for a duplicate.
        //
        // `stakernodes` is the one that has to stay: its `bynode` index is the
        // only way distribute_to_stakers() can enumerate a node's stakers, and
        // `byaccnode` answers both questions `stakes` was consulted for. So the
        // lookup moves UP to here, because is_new_staker feeds the nodeagg
        // staker_count below it.
        staker_nodes_table staker_nodes(get_self(), get_self().value);
        auto sn_idx = staker_nodes.get_index<"byaccnode"_n>();
        uint128_t composite_key = combine_keys(account.value, node_id);
        auto sn_itr = sn_idx.find(composite_key);

        bool is_new_staker = (sn_itr == sn_idx.end());

        // Update aggregate for the node (used for voting power and rewards)
        nodeagg_table aggregates(get_self(), get_self().value);
        auto agg_by_node = aggregates.get_index<"bynode"_n>();
        auto agg_itr = agg_by_node.find(node_id);

        if (agg_itr == agg_by_node.end()) {
            aggregates.emplace(account, [&](auto& a) {
                a.id = aggregates.available_primary_key();
                a.node_id = node_id;
                a.total = quantity;
                a.staker_count = 1;
            });
        } else {
            auto agg_pk_itr = aggregates.iterator_to(*agg_itr);
            aggregates.modify(agg_pk_itr, account, [&](auto& a) {
                a.total += quantity;
                if (is_new_staker) {
                    a.staker_count += 1;
                }
            });
        }


        // Update staker tracking for reward distribution
        // Uses the lookup taken above rather than repeating it.
        if(is_new_staker) {
            staker_nodes.emplace(account, [&](auto& sn) {
                sn.id = staker_nodes.available_primary_key();
                sn.account = account;
                sn.node_id = node_id;
                sn.amount = quantity;
            });
        } else {
            sn_idx.modify(sn_itr, account, [&](auto& sn) {
                sn.amount += quantity;
            });
        }
    }

    /**
     * @brief Move every stake position from one node onto another
     *
     * For when a provisional id resolves *well*: the node it stood for turns
     * out to be real and merges into a canonical entity. Stake placed on the
     * provisional id has to follow, or it sits in `nodeagg` under a hash the
     * registry no longer draws for — still the staker's, still locked, buying
     * nothing.
     *
     * Paginated. A popular node can have more stakers than one transaction can
     * touch, so this moves at most `limit` positions and leaves the rest; call
     * it again until `from_node` has no aggregate row left. Calling it once
     * more after that is a no-op rather than an error, so a caller can poll
     * without special-casing the end.
     *
     * @param from_node - the identity being retired
     * @param to_node - the identity that survives
     * @param limit - positions to move in this call (1-100)
     */
    ACTION migstake(checksum256 from_node, checksum256 to_node, uint32_t limit) {
        // Deliberately not gated on `paused`: this exists to repair identity,
        // which is exactly what an operator may need to do while halted.
        //
        // Self-auth is a centralisation point and should be named as one. The
        // decision this acts on is a governance outcome — a finalized
        // MERGE_ENTITY or RESOLVE_ID — but the contract does not learn node
        // ids from anchors, so it cannot verify that here. The blast radius is
        // bounded: this moves positions between nodes, it cannot move them to
        // an account, and every staker keeps the right to unstake whatever
        // lands on the survivor. What it can corrupt is the lottery's odds and
        // reward attribution, which is reason enough to tie it to a finalized
        // merge event once anchors carry the ids.
        require_auth(get_self());

        check(from_node != to_node, "Cannot migrate a node onto itself");
        check(limit > 0 && limit <= 100, "Limit must be 1-100");

        auto g = get_globals();
        staker_nodes_table staker_nodes(get_self(), get_self().value);
        auto sn_by_node = staker_nodes.get_index<"bynode"_n>();
        auto sn_by_accnode = staker_nodes.get_index<"byaccnode"_n>();

        asset migrated = asset(0, g.token_symbol);
        uint32_t new_stakers_on_target = 0;
        uint32_t moved = 0;

        while (moved < limit) {
            // Re-found each pass rather than advanced: the body either erases
            // this row or rewrites its node_id, and both move it out from
            // under an iterator held across the change.
            auto itr = sn_by_node.find(from_node);
            if (itr == sn_by_node.end()) break;

            name staker = itr->account;
            asset amount = itr->amount;

            auto existing = sn_by_accnode.find(combine_keys(staker.value, to_node));
            if (existing == sn_by_accnode.end()) {
                // No position on the survivor yet: rewrite this row's node_id
                // rather than erase and re-emplace. Cheaper, and same_payer
                // leaves the RAM bill with the staker who has been paying it
                // rather than quietly moving it to the contract.
                sn_by_node.modify(itr, same_payer, [&](auto& sn) {
                    sn.node_id = to_node;
                });
                new_stakers_on_target += 1;
            } else {
                sn_by_accnode.modify(existing, same_payer, [&](auto& sn) {
                    sn.amount += amount;
                });
                // The staker already counted toward the survivor's
                // staker_count; folding two positions into one must not count
                // them twice.
                auto pk_itr = staker_nodes.iterator_to(*itr);
                staker_nodes.erase(pk_itr);
            }

            migrated += amount;
            moved += 1;
        }

        if (migrated.amount == 0) return;

        nodeagg_table aggregates(get_self(), get_self().value);
        auto agg_by_node = aggregates.get_index<"bynode"_n>();

        // Credit the survivor.
        auto to_itr = agg_by_node.find(to_node);
        if (to_itr == agg_by_node.end()) {
            // The contract pays here: the staker who funded the original row
            // is not the one authorizing this call, and RAM cannot be billed
            // to an account that has not signed.
            aggregates.emplace(get_self(), [&](auto& a) {
                a.id = aggregates.available_primary_key();
                a.node_id = to_node;
                a.total = migrated;
                a.staker_count = new_stakers_on_target;
            });
        } else {
            auto to_pk = aggregates.iterator_to(*to_itr);
            aggregates.modify(to_pk, same_payer, [&](auto& a) {
                a.total += migrated;
                a.staker_count += new_stakers_on_target;
            });
        }

        // Debit the retired identity, and drop its row once it is empty.
        auto from_itr = agg_by_node.find(from_node);
        if (from_itr != agg_by_node.end()) {
            auto from_pk = aggregates.iterator_to(*from_itr);
            bool drained = (sn_by_node.find(from_node) == sn_by_node.end());
            if (drained) {
                aggregates.erase(from_pk);
            } else {
                // staker_count is unsigned: a subtraction past zero wraps to
                // four billion rather than throwing, and the lottery would
                // then read a node with a nonsense staker count forever. The
                // same for total, which asset allows to go negative.
                check(from_itr->staker_count >= moved, "Migration would underflow staker_count");
                check(from_itr->total >= migrated, "Migration would drive total negative");
                aggregates.modify(from_pk, same_payer, [&](auto& a) {
                    a.total -= migrated;
                    a.staker_count -= moved;
                });
            }
        }
    }

    /**
     * @brief Return every stake on a node to the accounts that placed it
     *
     * For when a provisional id resolves *badly*: the entity it stood for is
     * rejected, so there is nothing for the stake to follow. The tokens go
     * back rather than staying locked against a node that will never be drawn.
     *
     * Paginated for a harder reason than migstake: each refund is an inline
     * transfer, and a transaction can only carry so many. Keep `limit` small.
     *
     * @param node_id - the identity being abandoned
     * @param limit - positions to refund in this call (1-50)
     */
    ACTION refundstake(checksum256 node_id, uint32_t limit) {
        // See migstake on why this is self-auth and not paused-gated. Refunds
        // are the safer of the two: tokens can only go back to the account
        // that staked them, never to a caller's choosing.
        require_auth(get_self());
        check(limit > 0 && limit <= 50, "Limit must be 1-50 (each refund is an inline transfer)");

        auto g = get_globals();
        staker_nodes_table staker_nodes(get_self(), get_self().value);
        auto sn_by_node = staker_nodes.get_index<"bynode"_n>();

        asset refunded = asset(0, g.token_symbol);
        uint32_t closed = 0;

        while (closed < limit) {
            auto itr = sn_by_node.find(node_id);
            if (itr == sn_by_node.end()) break;

            name staker = itr->account;
            asset amount = itr->amount;

            if (amount.amount > 0) {
                transfer_tokens(get_self(), staker, amount,
                                "Refund: node " + checksum_to_hex(node_id).substr(0, 16) + " was not adopted");
            }

            // Same legacy sweep unstake() does. stake() stopped writing these,
            // and per-account scopes are unreachable from clear(), so this is
            // the only path that can ever free them.
            stakes_table stakes(get_self(), staker.value);
            auto stakes_by_node = stakes.get_index<"bynode"_n>();
            auto legacy_itr = stakes_by_node.find(node_id);
            if (legacy_itr != stakes_by_node.end()) {
                stakes.erase(stakes.iterator_to(*legacy_itr));
            }

            auto pk_itr = staker_nodes.iterator_to(*itr);
            staker_nodes.erase(pk_itr);

            refunded += amount;
            closed += 1;
        }

        if (closed == 0) return;

        nodeagg_table aggregates(get_self(), get_self().value);
        auto agg_by_node = aggregates.get_index<"bynode"_n>();
        auto agg_itr = agg_by_node.find(node_id);
        if (agg_itr == agg_by_node.end()) return;

        auto agg_pk = aggregates.iterator_to(*agg_itr);
        if (sn_by_node.find(node_id) == sn_by_node.end()) {
            aggregates.erase(agg_pk);
        } else {
            // As in migstake: unsigned wrap and negative totals are both
            // silent, and both are permanent once written.
            check(agg_itr->staker_count >= closed, "Refund would underflow staker_count");
            check(agg_itr->total >= refunded, "Refund would drive total negative");
            aggregates.modify(agg_pk, same_payer, [&](auto& a) {
                a.total -= refunded;
                a.staker_count -= closed;
            });
        }
    }

    /**
     * @brief Remove stake from a node
     *
     * @param account - Account removing stake
     * @param node_id - Node to unstake from
     * @param quantity - Amount to unstake
     */
    ACTION unstake(name account, checksum256 node_id, asset quantity) {
        require_auth(account);
        auto g = get_globals();
        check(quantity.symbol == g.token_symbol, "Invalid token symbol");
        check(quantity.amount > 0, "Must unstake positive amount");

        // The position, from stakernodes. Both questions this needs — does a
        // position exist, and is it large enough — are answered by the same
        // byaccnode index the write below already uses, which is why `stakes`
        // was a duplicate. The lookup moves UP because removing_all feeds the
        // nodeagg staker_count.
        staker_nodes_table staker_nodes(get_self(), get_self().value);
        auto sn_idx = staker_nodes.get_index<"byaccnode"_n>();
        uint128_t composite_key = combine_keys(account.value, node_id);
        auto sn_itr = sn_idx.find(composite_key);
        check(sn_itr != sn_idx.end(), "No stake found for this node");
        check(sn_itr->amount >= quantity, "Insufficient stake");

        bool removing_all = (sn_itr->amount == quantity);

        // Opportunistically clear any legacy `stakes` row. stake() no longer
        // writes them, and this is the only path that can reach them: the table
        // is scoped per account, and the TESTNET clear() says outright that it
        // cannot reach per-account scopes. Without this they would sit in RAM
        // for good.
        stakes_table stakes(get_self(), account.value);
        auto stakes_by_node = stakes.get_index<"bynode"_n>();
        auto legacy_itr = stakes_by_node.find(node_id);
        if (legacy_itr != stakes_by_node.end()) {
            auto legacy_pk_itr = stakes.iterator_to(*legacy_itr);
            if (removing_all) {
                stakes.erase(legacy_pk_itr);
            } else {
                stakes.modify(legacy_pk_itr, account, [&](auto& st) {
                    st.amount -= quantity;
                    st.last_updated = current_time_point();
                });
            }
        }

        // Update aggregate
        nodeagg_table aggregates(get_self(), get_self().value);
        auto agg_by_node = aggregates.get_index<"bynode"_n>();
        auto agg_itr = agg_by_node.find(node_id);
        check(agg_itr != agg_by_node.end(), "Aggregate not found");
        auto agg_pk_itr = aggregates.iterator_to(*agg_itr);


        aggregates.modify(agg_pk_itr, account, [&](auto& a) {
            a.total -= quantity;
            // Only decrement staker count if removing all stake
            if(removing_all) {
                a.staker_count -= 1;
            }
        });

        // Remove aggregate if no more stakers
        if (agg_itr->staker_count == 0) {
            aggregates.erase(agg_pk_itr);
        }


        // Update staker tracking, using the lookup taken above.
        if(removing_all) {
            // Remove staker tracking record
            sn_idx.erase(sn_itr);
        } else {
            // Update amount in tracking record
            sn_idx.modify(sn_itr, account, [&](auto& sn) {
                sn.amount -= quantity;
            });
        }

        // Transfer tokens back to account
        transfer_tokens(get_self(), account, quantity, "Unstake from node");
    }

    /**
     * @brief Claim pending staker rewards for a specific node
     *
     * When submissions are rejected, 50% of emission goes to stakers.
     * These rewards accumulate as pending and must be claimed.
     *
     * @param account - Account claiming rewards (must be authorized)
     * @param node_id - Node to claim rewards from
     */
    ACTION claimreward(name account, checksum256 node_id) {
        require_auth(account);

        // Get pending rewards for this account and node
        pending_rewards_table pending(get_self(), account.value);
        auto pending_by_node = pending.get_index<"bynode"_n>();
        auto itr = pending_by_node.find(node_id);
        check(itr != pending_by_node.end(), "No pending rewards for this node");
        auto pending_pk_itr = pending.iterator_to(*itr);

        asset reward_amount = pending_pk_itr->amount;
        check(reward_amount.amount > 0, "No rewards to claim");

        // Remove the pending reward record
        pending.erase(pending_pk_itr);
        // Transfer tokens from contract escrow to the staker
        transfer_tokens(get_self(), account, reward_amount,
                    "Staker reward from node " + checksum_to_hex(node_id).substr(0, 16));
    }

    /**
     * @brief Claim all pending staker rewards across all nodes
     *
     * Convenience function to claim from all nodes at once.
     *
     * @param account - Account claiming rewards (must be authorized)
     */
    ACTION claimall(name account) {
        require_auth(account);

        pending_rewards_table pending(get_self(), account.value);

        uint64_t total_claimed = 0;
        uint32_t node_count = 0;

        // Collect all rewards (avoid iterator invalidation)
        std::vector<std::pair<checksum256, asset>> rewards_to_claim;
        for(auto itr = pending.begin(); itr != pending.end(); ++itr) {
            if(itr->amount.amount > 0) {
                rewards_to_claim.push_back({itr->node_id, itr->amount});
                total_claimed += itr->amount.amount;
                node_count++;
            }
        }

        check(total_claimed > 0, "No pending rewards to claim");

        // Remove all pending reward records
        auto itr = pending.begin();
        while(itr != pending.end()) {
            itr = pending.erase(itr);
        }

        // Transfer total rewards from contract escrow in single transaction
        auto g = get_globals();
        transfer_tokens(get_self(), account, asset(total_claimed, g.token_symbol),
                    "Staker rewards from " + std::to_string(node_count) + " nodes");
    }

    /**
     * @brief Initialize contract state
     *
     * @param oracle - Initial Fractally oracle account
     * @param token_contract - Token contract for MUS token
     */
    ACTION init(name oracle, name token_contract, symbol token_symbol) {
        require_auth(get_self());

        globals_singleton globals(get_self(), get_self().value);
        check(!globals.exists(), "Already initialized");

        // Validate oracle account exists
        check(is_account(oracle), "Oracle account does not exist");

        // Validate token contract exists
        check(is_account(token_contract), "Token contract account does not exist");
        check(token_contract != get_self(), "Token contract cannot be self");

        // Validate token symbol
        check(token_symbol.is_valid(), "Invalid token symbol");
        check(token_symbol.precision() <= 18, "Token precision too high (max 18)");

        // Validate token contract implements eosio.token interface for configured symbol
        validate_token_contract(token_contract, token_symbol);

        global_state g;
        g.x = 1; // Start at 1 to avoid log(0)
        g.carry = 0.0;
        g.round = 0;
        g.fractally_oracle = oracle;
        g.token_contract = token_contract;
        g.token_symbol = token_symbol;

        // Initialize governance parameters with defaults
        g.approval_threshold_bp = 9000;  // 90% approval required
        g.max_vote_weight = 100;         // Cap voting weight at 100 Respect
        g.attestor_respect_threshold = 50; // Require 50 Respect to attest

        globals.set(g, get_self());
    }

    /**
     * @brief Reinitialize contract configuration (recovery from init errors)
     *
     * Allows contract owner to fix configuration errors after initial deployment
     * without requiring contract redeployment. Only updates oracle and token_contract.
     * Does NOT reset x, carry, round, or governance parameters.
     *
     * @param oracle - Fractally oracle account (updates Respect values)
     * @param token_contract - Token contract account (MUS token)
     *
     * @pre Contract must be initialized
     * @pre Requires contract authority
     * @pre Oracle and token_contract must be valid accounts
     */
    ACTION reinit(name oracle, name token_contract, symbol token_symbol) {
        require_auth(get_self());

        globals_singleton globals(get_self(), get_self().value);
        check(globals.exists(), "Contract not initialized - use init() first");

        // Validate oracle account exists
        check(is_account(oracle), "Oracle account does not exist");

        // Validate token contract exists
        check(is_account(token_contract), "Token contract account does not exist");
        check(token_contract != get_self(), "Token contract cannot be self");

        // Validate token symbol
        check(token_symbol.is_valid(), "Invalid token symbol");
        check(token_symbol.precision() <= 18, "Token precision too high (max 18)");

        // Validate token contract implements eosio.token interface for configured symbol
        validate_token_contract(token_contract, token_symbol);

        auto g = globals.get();

        // If changing token_contract or token_symbol, enforce economy-empty safety
        bool changing_token = (token_contract != g.token_contract || token_symbol != g.token_symbol);
        if (changing_token) {
            check(g.paused, "Contract must be paused before changing token config (call pause() first)");

            // Ensure no active stakes
            nodeagg_table aggregates(get_self(), get_self().value);
            check(aggregates.begin() == aggregates.end(),
                  "Cannot change token: active stakes exist (unstake all first)");

            staker_nodes_table staker_nodes(get_self(), get_self().value);
            check(staker_nodes.begin() == staker_nodes.end(),
                  "Cannot change token: staker node records exist");

            // Ensure no unfinalized escrows with balance
            anchors_table anchors(get_self(), get_self().value);
            for (auto itr = anchors.begin(); itr != anchors.end(); ++itr) {
                check(itr->finalized || itr->escrowed_amount == 0,
                      "Cannot change token: unfinalized escrows with balance exist (finalize all first)");
            }

            // Ensure contract balance of old token is zero
            auto old_balance = get_token_balance(g.token_contract, get_self(), g.token_symbol.code());
            check(old_balance.amount == 0,
                  "Cannot change token: contract still holds " + old_balance.to_string() +
                  " (drain balance first)");
        }

        // Update oracle, token_contract, and token_symbol; preserve all other state
        g.fractally_oracle = oracle;
        g.token_contract = token_contract;
        g.token_symbol = token_symbol;
        globals.set(g, get_self());
    }

    /**
     * @brief Notification action for off-chain indexers
     *
     * This action is called inline to emit events that indexers can monitor.
     * It performs no state changes and exists solely for event logging.
     *
     * @param author - Account that created the anchor
     * @param type - Event type code
     * @param hash - SHA256 hash of the event
     * @param anchor_id - Auto-incrementing anchor ID
     * @param submission_number - Global submission counter (x)
     */
    [[eosio::action]]
    void anchorevent(name author, uint8_t type, checksum256 hash,
                     uint64_t anchor_id, uint64_t submission_number) {
        // This is a notification action - no authorization required
        // Indexers listen to this action to track new anchors
        // No state changes occur here
    }

    /**
     * @brief Clear all data (for testing only)
     *
     * =========================================================================
     * ⚠️  DANGER: This action is DISABLED by default for production safety ⚠️
     * =========================================================================
     *
     * COMPILE-TIME GUARD:
     * - Only available when compiled with -DTESTNET flag
     * - Automatically excluded from production builds
     * - Production builds should NEVER include -DTESTNET flag
     *
     * RUNTIME SAFETY GUARDS:
     * - Only works if total anchors <= 100 (prevents production misuse)
     * - Only works if total stake == 0 (prevents destroying value)
     * - Requires contract authority
     *
     * PRODUCTION DEPLOYMENT CHECKLIST:
     * ❌ DO NOT compile with -DTESTNET flag
     * ❌ DO NOT enable this action in production
     * ✅ Compile for production: eosio-cpp -o polaris.wasm polaris.music.cpp
     * ✅ Verify clear() is not in ABI before deployment
     *
     * To enable for testnet: eosio-cpp -DTESTNET -o polaris.wasm polaris.music.cpp
     */
#ifdef TESTNET
    /**
     * @brief Clear all contract data (DEVELOPMENT/TESTING ONLY)
     *
     * ⚠️⚠️⚠️ EXTREMELY DANGEROUS - USE WITH CAUTION ⚠️⚠️⚠️
     *
     * Resets the contract to initial state by erasing all table data.
     * Intended ONLY for development, testing, and testnet resets.
     *
     * **SAFETY CHECKS** (prevent accidental production data loss):
     * 1. Anchor limit: Fails if >100 anchors exist (indicates production use)
     * 2. Stake protection: Fails if any tokens are staked (prevents value destruction)
     *
     * **TABLES CLEARED**:
     * - anchors: All event anchors
     * - votes: All voting records
     * - respect: All Respect values
     * - stakes: All token stakes
     * - nodeagg: All stake aggregates
     * - likeagg: All like aggregates
     *
     * **PRESERVED DATA**:
     * - globals: Contract configuration (oracle, token_contract, governance params)
     *
     * @pre Requires contract authority (get_self())
     * @pre Anchor count <= 100
     * @pre Total staked tokens = 0
     * @pre Contract compiled with -DTESTNET flag
     *
     * **WARNING**: This action is DANGEROUS in production. Only use on testnets
     * or for local development. Production contracts should NEVER include this action.
     * Ensure -DTESTNET is NOT used when compiling for production deployment.
     *
     * **Example usage** (testnet reset only):
     * ```
     * cleos push action polaris clear '[]' -p polaris@active
     * ```
     */
    ACTION clear() {
        require_auth(get_self());

        // SAFETY CHECK 1: Prevent clearing production data
        // Production systems will have >100 anchors, so this prevents accidents
        anchors_table anchors(get_self(), get_self().value);
        uint64_t anchor_count = std::distance(anchors.begin(), anchors.end());
        check(anchor_count <= 100, "Cannot clear: too many anchors (production data detected)");

        // SAFETY CHECK 2: Prevent destroying staked value
        // If tokens are staked, clearing would destroy user funds - absolutely prevent this
        nodeagg_table nodeagg(get_self(), get_self().value);
        uint64_t total_staked = 0;
        for(auto itr = nodeagg.begin(); itr != nodeagg.end(); ++itr) {
            total_staked += itr->total.amount;
        }
        check(total_staked == 0, "Cannot clear: tokens are staked (would destroy value)");

        // Clear all tables (reuse anchors table from safety check)
        auto anchors_itr = anchors.begin();
        while(anchors_itr != anchors.end()) {
            anchors_itr = anchors.erase(anchors_itr);
        }

        votes_table votes(get_self(), get_self().value);
        auto votes_itr = votes.begin();
        while(votes_itr != votes.end()) {
            votes_itr = votes.erase(votes_itr);
        }

        respect_table respect(get_self(), get_self().value);
        auto respect_itr = respect.begin();
        while(respect_itr != respect.end()) {
            respect_itr = respect.erase(respect_itr);
        }

        attestations_table attestations(get_self(), get_self().value);
        auto att_itr = attestations.begin();
        while(att_itr != attestations.end()) {
            att_itr = attestations.erase(att_itr);
        }

        likeagg_table likeagg(get_self(), get_self().value);
        auto likeagg_itr = likeagg.begin();
        while(likeagg_itr != likeagg.end()) {
            likeagg_itr = likeagg.erase(likeagg_itr);
        }

        // Reuse nodeagg table from safety check above
        auto nodeagg_itr = nodeagg.begin();
        while(nodeagg_itr != nodeagg.end()) {
            nodeagg_itr = nodeagg.erase(nodeagg_itr);
        }

        // The sponsorship bookkeeping goes with the rows it describes. Every
        // anchor, tally and vote above has just been erased, so every row the
        // contract was holding open is gone; leaving the counters behind would
        // have the contract refusing to sponsor against an outstanding total
        // that no longer corresponds to anything.
        ram_credits_table credits(get_self(), get_self().value);
        auto credit_itr = credits.begin();
        while(credit_itr != credits.end()) {
            credit_itr = credits.erase(credit_itr);
        }

        self_paid_table selfpaid(get_self(), get_self().value);
        auto selfpaid_itr = selfpaid.begin();
        while(selfpaid_itr != selfpaid.end()) {
            selfpaid_itr = selfpaid.erase(selfpaid_itr);
        }

        // The policy itself survives — it is a setting, and an operator who
        // tuned it does not expect a clear to undo that. Only the measurement
        // of what is open is reset, to the truth, which is nothing.
        ram_policy_singleton policy_table(get_self(), get_self().value);
        if (policy_table.exists()) {
            auto policy = policy_table.get();
            policy.rows_outstanding = 0;
            policy_table.set(policy, get_self());
        }

        // Note: likes and stakes tables are scoped by account and cannot be
        // cleared from contract scope. These would need to be cleared per-account
        // or through a separate cleanup mechanism if needed.

        // Reset globals
        globals_singleton globals(get_self(), get_self().value);
        globals.remove();
    }
#endif // TESTNET

private:
    // ============ CONSTANTS ============

    // Event type validation ranges
    static constexpr uint8_t MIN_EVENT_TYPE = 1;
    static constexpr uint8_t MAX_EVENT_TYPE = 99;
    static constexpr uint8_t MIN_CONTENT_TYPE = 20;
    static constexpr uint8_t MAX_CONTENT_TYPE = 39;

    // Timestamp validation (2023-01-01 00:00:00 UTC)
    static constexpr uint32_t MIN_VALID_TIMESTAMP = 1672531200;

    // Minimum distinct voters for a result to count. Without this, approval
    // needed only that *someone* voted, and voter_respect defaults to 1 for
    // accounts with no Respect record — so an author could pass their own
    // submission at 100% with a single unopposed self-vote.
    static constexpr uint32_t MIN_QUORUM_VOTERS = 3;

    // Longest curator comment accepted on a vote. Never stored on chain — see
    // the note on vote() — so this bounds bandwidth and history, not RAM.
    static constexpr size_t MAX_VOTE_MEMO = 280;

    // Upper bound on vote rows erased per reclaim() call. Keeps a single
    // transaction inside the CPU limit regardless of how many people voted;
    // callers repeat until the anchor is gone.
    static constexpr uint32_t MAX_RECLAIM_ROWS = 100;

    /**
     * Smallest reward worth opening a pendingrwd row for.
     *
     * A new row costs ~336 bytes, plus ~108 the first time an account appears,
     * and the CONTRACT pays for both. distribute_to_stakers() fans out across
     * every node and every staker on each rejection, so without a floor a
     * single rejected submission can open a permanent, contract-funded row for
     * every staker in the system to hold a fraction of a cent — and rows only
     * disappear when a staker chooses to claim.
     *
     * 1000 atomic units is 0.1 MUS at the default precision of 4. Dust below it
     * is not recorded and stays with the contract: a real if tiny loss to the
     * staker, against a permanent liability the whole network funds. Adding to
     * an EXISTING row is always allowed, since that costs no new RAM.
     */
    static constexpr uint64_t MIN_PENDING_REWARD = 1000;

    /*
     * FINALIZE_BACKSTOP_SECONDS was here, and it is worth knowing why it is
     * not any more, because it was removed on purpose and it cost something.
     *
     * It existed to stop exactly what this contract now allows. Its comment
     * read: "with no quorum there is no path to finalize(), its escrow is
     * locked permanently, and reclaim() can never free its rows because
     * reclaim() requires finalization. This is the escape." Thirty days past
     * the deadline, finalize() succeeded regardless of turnout and took the
     * rejected path.
     *
     * The escape had its own leak, and that is what removed it. A submission
     * nobody voted on was finalized as REJECTED, and the rejected path splits
     * escrow between down-voters and stakers. With no down-voters the whole
     * share returned as remainder, and distribute_to_stakers() returns early
     * when total_staked is zero — so the tokens stayed in the contract with
     * no action able to move them. Minted, counted in supply, unspendable.
     *
     * So: one leak traded for another, deliberately.
     *   - Gone: escrow dead-ended on submissions nobody judged.
     *   - Kept: escrow locked indefinitely on those same submissions, and
     *     their 896 bytes charged to the RAM sponsorship pool for good.
     *
     * The second is a backlog rather than a trap: anyone who wants those
     * rows back votes on the submission, and once three voters and the
     * window have passed it resolves either way and reclaim() works. What
     * remains is an asymmetry — creating a submission is sponsored, clearing
     * an unwanted one takes three people — bounded by rows_per_account and
     * by accounts not being free to create. Watch rows_outstanding.
     *
     * The change that would end both: make the rejected path not dead-end.
     * Send escrow with no recipient somewhere with a path out — burnt, or to
     * a treasury governance can spend — and the backstop becomes safe again.
     * See docs/20-vote-window-rules.md.
     */

    // ============ DATA STRUCTURES ============

    /**
     * @brief Anchored events table
     *
     * Stores minimal on-chain data about each event. Full event data is
     * retrieved from off-chain storage using the hash.
     */
    TABLE anchor {
        uint64_t    id;              // Auto-incrementing primary key
        name        author;          // Account that submitted
        uint8_t     type;           // Event type code
        checksum256 hash;           // SHA256 of canonical event
        std::string event_cid;      // IPFS CIDv1 of full event JSON
        std::optional<checksum256> parent; // Parent for threading
        uint32_t    ts;             // Original timestamp
        std::vector<name> tags;     // Searchable tags
        uint32_t    expires_at;     // When voting closes
        bool        finalized;      // Rewards distributed?
        uint64_t    escrowed_amount = 0; // Tokens minted and held in escrow
        uint64_t    submission_x = 0;    // Value of g.x at submission time

        uint64_t primary_key() const { return id; }
        checksum256 by_hash() const { return hash; }
        uint64_t by_author() const { return author.value; }

        EOSLIB_SERIALIZE(anchor, (id)(author)(type)(hash)(event_cid)(parent)
                                 (ts)(tags)(expires_at)(finalized)
                                 (escrowed_amount)(submission_x))
    };

    /**
     * @brief Vote records with Respect weights
     */
    TABLE vote_record {
        uint64_t    id;             // Primary key
        checksum256 tx_hash;        // Event being voted on
        name        voter;          // Who voted
        int8_t      val;           // Vote: +1, 0, -1
        uint32_t    weight;        // Respect weight at vote time
        time_point  ts;            // When voted

        uint64_t primary_key() const { return id; }
        uint128_t by_voter_hash() const {
            return combine_keys(voter.value, tx_hash);
        }
        checksum256 by_hash() const { return tx_hash; }

        EOSLIB_SERIALIZE(vote_record, (id)(tx_hash)(voter)(val)(weight)(ts))
    };

    /**
     * @brief Fractally Respect values
     */
    TABLE respect_record {
        name        account;        // Account with Respect
        uint32_t    respect;       // Current Respect value
        uint64_t    round;         // Election round number
        time_point  updated_at;    // Last update time

        uint64_t primary_key() const { return account.value; }

        EOSLIB_SERIALIZE(respect_record, (account)(respect)(round)(updated_at))
    };

    /**
     * @brief Individual stake records (scoped by account)
     */
    TABLE stake_record {
        uint64_t    id;             // Primary key (surrogate)
        checksum256 node_id;        // What's being staked on
        asset       amount;         // Amount staked
        time_point  staked_at;      // When first staked
        time_point  last_updated;   // Last change

        uint64_t primary_key() const { return id; }
        checksum256 by_node() const { return node_id; }

        EOSLIB_SERIALIZE(stake_record, (id)(node_id)(amount)(staked_at)(last_updated))
    };


    /**
     * @brief Aggregated stakes by node
     */
    TABLE node_aggregate {
        uint64_t    id;             // Primary key (surrogate)
        checksum256 node_id;        // Node identifier
        asset       total;          // Total staked
        uint32_t    staker_count;   // Number of stakers

        uint64_t primary_key() const { return id; }
        checksum256 by_node() const { return node_id; }

        EOSLIB_SERIALIZE(node_aggregate, (id)(node_id)(total)(staker_count))
    };


    /**
     * @brief Staker tracking for reward distribution
     *
     * Tracks which accounts have stakes on which nodes.
     * This enables iterating all stakers for a node when distributing rewards.
     */
    TABLE staker_node {
        uint64_t    id;             // Primary key
        name        account;        // Staker account
        checksum256 node_id;        // Node being staked on
        asset       amount;         // Current stake amount (cached for quick access)

        uint64_t primary_key() const { return id; }
        checksum256 by_node() const { return node_id; }
        uint64_t by_account() const { return account.value; }
        uint128_t by_account_node() const {
            return combine_keys(account.value, node_id);
        }

        EOSLIB_SERIALIZE(staker_node, (id)(account)(node_id)(amount))
    };

    /**
     * @brief Attestation records for high-value submissions
     */
    TABLE attestation {
        uint64_t    id;
        checksum256 tx_hash;        // Event attested
        name        attestor;       // Who attested
        uint8_t     type;          // Event type confirmed
        time_point  ts;            // When attested

        uint64_t primary_key() const { return id; }
        checksum256 by_hash() const { return tx_hash; }

        EOSLIB_SERIALIZE(attestation, (id)(tx_hash)(attestor)(type)(ts))
    };

    /**
     * @brief Like records (scoped by account)
     */
    TABLE like_record {
        uint64_t    id;                 // Primary key (surrogate)
        checksum256 node_id;            // Liked entity
        std::vector<checksum256> path;  // Discovery path
        time_point  liked_at;           // When liked

        uint64_t primary_key() const { return id; }
        checksum256 by_node() const { return node_id; }

        EOSLIB_SERIALIZE(like_record, (id)(node_id)(path)(liked_at))
    };


    /**
     * @brief Aggregated likes by node
     */
    TABLE like_aggregate {
        uint64_t    id;             // Primary key (surrogate)
        checksum256 node_id;        // Node identifier
        uint32_t    like_count;     // Number of likes

        uint64_t primary_key() const { return id; }
        checksum256 by_node() const { return node_id; }

        EOSLIB_SERIALIZE(like_aggregate, (id)(node_id)(like_count))
    };

    /**
     * @brief Per-anchor vote tally (aggregate vote weights)
     *
     * One row per anchor. Updated atomically with individual vote rows.
     * Used by finalize() for settlement and by the Curate UI for display.
     */
    TABLE vote_tally {
        uint64_t    anchor_id;         // Primary key (matches anchor.id)
        checksum256 tx_hash;           // Anchor event hash (for lookup)
        uint64_t    up_weight = 0;     // Sum of upvote weights
        uint64_t    down_weight = 0;   // Sum of downvote weights
        uint32_t    up_voter_count = 0;   // Number of upvoters
        uint32_t    down_voter_count = 0; // Number of downvoters
        time_point  updated_at;        // Last tally update

        uint64_t primary_key() const { return anchor_id; }
        checksum256 by_hash() const { return tx_hash; }

        EOSLIB_SERIALIZE(vote_tally, (anchor_id)(tx_hash)(up_weight)(down_weight)
                                     (up_voter_count)(down_voter_count)(updated_at))
    };


    /**
     * @brief Pending staker rewards (scoped by account)
     *
     * Tracks unclaimed rewards from rejected submissions.
     * Stakers call claimreward() to collect their share.
     */
    TABLE pending_reward {
        uint64_t    id;             // Primary key (surrogate)
        checksum256 node_id;        // Node where stake earned rewards
        asset       amount;         // Unclaimed reward amount
        time_point  earned_at;      // When reward was earned
        time_point  last_updated;   // Last time reward was added

        uint64_t primary_key() const { return id; }
        checksum256 by_node() const { return node_id; }

        EOSLIB_SERIALIZE(pending_reward, (id)(node_id)(amount)(earned_at)(last_updated))
    };


    /**
     * @brief Global state singleton
     */
    TABLE global_state {
        uint64_t    x;              // Global submission counter
        double      carry;          // Fractional emission accumulator
        uint64_t    round;          // Current round
        name        fractally_oracle; // Who can update Respect
        name        token_contract; // Token contract (e.g. eosio.token compatible)
        symbol      token_symbol;   // Token symbol+precision (e.g. symbol("MUS",4) or symbol("POL",8))
        name        council_account; // Optional: authorized council attestor (e.g., council.pol on mainnet)

        // Configurable governance parameters
        uint64_t    approval_threshold_bp = 9000;  // 90% (in basis points: 9000/10000)
        uint32_t    max_vote_weight = 100;         // Maximum voting weight cap
        uint32_t    attestor_respect_threshold = 50; // Minimum Respect to be attestor

        // Emergency controls
        bool        paused = false; // Emergency pause flag

        // Configurable voting windows (in seconds)
        uint32_t    vote_window_release = 604800;      // 7 days for releases
        uint32_t    vote_window_mint = 259200;         // 3 days for mint entity
        uint32_t    vote_window_resolve = 172800;      // 2 days for ID resolution
        uint32_t    vote_window_claim = 259200;        // 3 days for add/edit claims
        uint32_t    vote_window_merge = 432000;        // 5 days for entity merges
        uint32_t    vote_window_default = 86400;       // 1 day for others

        // Configurable emission multipliers
        uint64_t    multiplier_release = 100000000;    // CREATE_RELEASE_BUNDLE (100M)
        uint64_t    multiplier_mint = 100000;          // MINT_ENTITY
        uint64_t    multiplier_resolve = 5000;         // RESOLVE_ID
        uint64_t    multiplier_add_claim = 1000000;    // ADD_CLAIM (1M)
        uint64_t    multiplier_edit_claim = 1000;      // EDIT_CLAIM
        uint64_t    multiplier_merge = 20000;          // MERGE_ENTITY

        // Distribution ratios (in basis points, 10000 = 100%)
        uint64_t    approved_author_pct = 5000;    // 50% to author if approved
        uint64_t    approved_voters_pct = 5000;    // 50% to voters if approved (equal distribution)
        uint64_t    approved_stakers_pct = 0;      // 0% to stakers if approved
        uint64_t    rejected_voters_pct = 5000;    // 50% to no-voters if rejected (equal distribution)
        uint64_t    rejected_stakers_pct = 5000;   // 50% to stakers if rejected

        /**
         * Escrow that was distributed to nobody, and now belongs to the
         * contract to spend.
         *
         * The tokens never move: put() mints escrow to get_self() and this
         * counts the part of that balance no account can claim. Before this
         * existed those tokens were still here — they were simply
         * indistinguishable from active escrow and from pending_reward
         * obligations, so the contract's balance could not be decomposed and
         * nobody could tell whether it added up. That is the leak: not lost
         * tokens, unaccountable ones.
         *
         * Credited by distribute_rewards_rejected when a share has no
         * recipient, and spent by spendtreas.
         */
        uint64_t    treasury = 0;

        EOSLIB_SERIALIZE(global_state, (x)(carry)(round)(fractally_oracle)(token_contract)(token_symbol)(council_account)
                        (approval_threshold_bp)(max_vote_weight)(attestor_respect_threshold)
                        (paused)
                        (vote_window_release)(vote_window_mint)(vote_window_resolve)
                        (vote_window_claim)(vote_window_merge)(vote_window_default)
                        (multiplier_release)(multiplier_mint)(multiplier_resolve)
                        (multiplier_add_claim)(multiplier_edit_claim)(multiplier_merge)
                        (approved_author_pct)(approved_voters_pct)(approved_stakers_pct)
                        (rejected_voters_pct)(rejected_stakers_pct)
                        (treasury))
    };

    /**
     * @brief Parameters for the sponsored-node lottery
     *
     * The visualization opens on a node chosen by a periodic weighted draw:
     * more stake, better odds; no stake, still a chance. The draw itself runs
     * off chain — a contract cannot hash a block (there is no get_block_id,
     * and tapos comes from the transaction header, so the submitter picks it),
     * and holding every node in RAM to pick one would cost more than the
     * feature is worth. What lives here is the part that must not be the
     * operator's to choose: the rules.
     *
     * Deliberately a singleton of its own rather than three more fields on
     * global_state. That struct is already `set` on testnet, and eosio
     * unpacks a singleton against the current struct definition — stored bytes
     * shorter than the struct is a read failure, not a defaulted field. A new
     * table has no stored rows to be short, so get_or_default() returns these
     * defaults cleanly on first read and there is nothing to migrate.
     */
    TABLE lottery_config {
        // Chunks every eligible node carries before any stake is counted.
        // This is what gives an unstaked node a chance, and it sets the
        // exchange rate between tokens and attention: with base B, N eligible
        // nodes and S tokens on one of them, that node wins S/(S + N*B) of
        // periods. The price of a given probability therefore scales with the
        // size of the registry.
        uint64_t base_weight = 1;

        // Length of a draw period, in blocks. 172800 is 24h at half-second
        // blocks. Counted in blocks rather than seconds so the boundary is
        // exactly reproducible by anyone: period = block_num / period_blocks.
        // Missed rounds make a period slightly longer than 24h in wall-clock
        // terms, which is the acceptable cost of that determinism.
        uint32_t period_blocks = 172800;

        // How far after the period's first block the seed block sits.
        //
        // This gap is the security property, not a tuning knob. Stakes are
        // snapshotted at the period's first block; the seed is the id of a
        // block that does not exist yet at that moment. Without the gap, a
        // staker could read the seed, compute which node would win, and stake
        // to become it before the draw was taken. 120 blocks is about a
        // minute.
        uint32_t seed_delay_blocks = 120;

        EOSLIB_SERIALIZE(lottery_config, (base_weight)(period_blocks)(seed_delay_blocks))
    };

    /**
     * @brief How much RAM the contract buys on a submitter's behalf
     *
     * Antelope bills a row to the account named at `emplace`, and `put()` and
     * `vote()` named the submitter. So an account with no RAM could read the
     * registry and could `like` — the one action whose body deliberately
     * writes nothing — and nothing else. Not submit, and not vote, which is
     * the cheaper action and the first one anybody takes. Resource providers
     * do not reach this: they cover CPU and NET by becoming the first
     * authorizer, while RAM is billed at the emplace call site whoever else
     * signed.
     *
     * So the contract pays. Not as an allowance that runs out and leaves the
     * account stranded, but as the normal case: `emplace(get_self(), …)` bills
     * the contract account, which needs no extra authorization because the
     * payer is the executing contract itself.
     *
     * What is capped is how much a single account may have *outstanding* at
     * once — rows the contract is holding open on their behalf right now. A
     * submission takes two of them and gives them back when it is reclaimed,
     * so the cap is a limit on unconfirmed work in flight rather than a
     * lifetime ration. Someone who submits, waits for the vote to close and
     * reclaims can keep going forever; someone opening fifty submissions at
     * once cannot.
     *
     * That separation is the point. Who pays is a policy — the contract, so
     * that nobody meets a wall on their first action. How much you may have in
     * flight is a rate limit, and it has nothing to do with RAM.
     *
     * An account at its cap may still act by paying its own RAM, as everyone
     * did before this existed. Those rows are recorded in `self_paid`, because
     * reclaim must not credit them back to an allowance that never funded
     * them. The exception is marked rather than the rule: sponsorship is the
     * common case and costs nothing to record, while the bypass writes one
     * small row, paid by the account that chose it.
     *
     * Deliberately its own singleton rather than fields on `global_state`, for
     * the reason `lottery_config` gives: that struct is already `set` on
     * testnet and eosio unpacks a singleton against the current definition, so
     * stored bytes shorter than the struct is a read failure, not a defaulted
     * field. A new table has no stored rows to be short.
     */
    TABLE ram_policy {
        // The off switch. Immutable code, mutable policy: if sponsorship is
        // draining faster than expected, this stops new grants without a
        // redeploy and without disturbing rows already open.
        bool enabled = true;

        // Rows the contract will hold open for one account at a time.
        //
        // Measured 2026-10-14 against Jungle4: one release submission costs
        // 896 bytes across its two rows — the anchor and its zeroed tally —
        // which is about 448 a row. The default is ten submissions in flight
        // (20 rows) plus ten open votes, so a newcomer can take part in
        // curation as well as add to the registry before anything is asked of
        // them.
        uint32_t rows_per_account = 30;

        // The global ceiling, and the only thing standing between this and an
        // unbounded bill. A contract cannot read its own RAM balance — there
        // is no intrinsic for it — so it cannot stop when the tank runs dry;
        // it can only stop when it is holding as much open as it was told to.
        //
        // Outstanding, not granted: rows come back when they are reclaimed, so
        // this is the high-water mark of concurrent sponsorship rather than a
        // lifetime budget that erodes while the RAM behind it sits free.
        //
        // 3,000 rows is about 1.3 MB, which at the measured price is roughly
        // 274 EOS of RAM the contract must own — and own, not spend: RAM is an
        // asset and sells back. A starting point, not a recommendation.
        uint64_t max_total_rows = 3000;

        // Rows the contract is holding open right now, all accounts. State
        // rather than policy, and setrampolicy leaves it alone.
        uint64_t rows_outstanding = 0;

        EOSLIB_SERIALIZE(ram_policy, (enabled)(rows_per_account)(max_total_rows)(rows_outstanding))
    };

    /**
     * @brief What one account currently has open on the contract's RAM
     *
     * The row itself is paid for by the contract, and outside the cap —
     * charging an account for the bookkeeping that tracks its own sponsorship
     * would be a strange thing to explain. It is created when the account
     * first has something sponsored, and kept at zero rather than erased when
     * everything is reclaimed: a hundred-odd bytes against the alternative of
     * erasing and re-creating it on every cycle, which costs more in write
     * traffic than it saves in RAM.
     */
    TABLE ram_credit {
        name     account;
        uint32_t rows_outstanding = 0;

        uint64_t primary_key() const { return account.value; }

        EOSLIB_SERIALIZE(ram_credit, (account)(rows_outstanding))
    };

    /**
     * @brief Submissions whose rows the submitter paid for
     *
     * Written only when an account at its cap goes ahead anyway on its own
     * RAM, and paid for by that account. Reclaim reads it to know not to
     * credit those rows back to a sponsorship that never funded them, then
     * erases it — which returns these bytes to the account too.
     *
     * The alternative is reading the row's payer, which the chain records and
     * `get_table_rows` will show you with `show_payer`, but which a contract
     * cannot see: the database intrinsics return row data and iterators and
     * never a payer, and multi_index exposes no accessor for it. The fact
     * exists; the code that needs it cannot reach it.
     *
     * Anchors written before this existed have no row here and were paid for
     * by their authors. Reclaiming one therefore looks like reclaiming a
     * sponsored submission, and decrements a counter that is already zero,
     * which floors harmlessly.
     */
    TABLE self_paid {
        uint64_t anchor_id;

        uint64_t primary_key() const { return anchor_id; }

        EOSLIB_SERIALIZE(self_paid, (anchor_id))
    };

    // Table type definitions
    typedef eosio::multi_index<"anchors"_n, anchor,
        indexed_by<"byhash"_n, const_mem_fun<anchor, checksum256, &anchor::by_hash>>,
        indexed_by<"byauthor"_n, const_mem_fun<anchor, uint64_t, &anchor::by_author>>
    > anchors_table;

    typedef eosio::multi_index<"votes"_n, vote_record,
        indexed_by<"byvoterhash"_n, const_mem_fun<vote_record, uint128_t, &vote_record::by_voter_hash>>,
        indexed_by<"byhash"_n, const_mem_fun<vote_record, checksum256, &vote_record::by_hash>>
    > votes_table;

    typedef eosio::multi_index<"respect"_n, respect_record> respect_table;

    typedef eosio::multi_index<"stakes"_n, stake_record,
        indexed_by<"bynode"_n, const_mem_fun<stake_record, checksum256, &stake_record::by_node>>
    > stakes_table;

    typedef eosio::multi_index<"nodeagg"_n, node_aggregate,
        indexed_by<"bynode"_n, const_mem_fun<node_aggregate, checksum256, &node_aggregate::by_node>>
    > nodeagg_table;
    typedef eosio::multi_index<"stakernodes"_n, staker_node,
        indexed_by<"bynode"_n, const_mem_fun<staker_node, checksum256, &staker_node::by_node>>,
        indexed_by<"byaccount"_n, const_mem_fun<staker_node, uint64_t, &staker_node::by_account>>,
        indexed_by<"byaccnode"_n, const_mem_fun<staker_node, uint128_t, &staker_node::by_account_node>>
    > staker_nodes_table;
    typedef eosio::multi_index<"attestations"_n, attestation,
        indexed_by<"byhash"_n, const_mem_fun<attestation, checksum256, &attestation::by_hash>>
    > attestations_table;
    typedef eosio::multi_index<"likes"_n, like_record,
        indexed_by<"bynode"_n, const_mem_fun<like_record, checksum256, &like_record::by_node>>
    > likes_table;

    typedef eosio::multi_index<"likeagg"_n, like_aggregate,
        indexed_by<"bynode"_n, const_mem_fun<like_aggregate, checksum256, &like_aggregate::by_node>>
    > likeagg_table;

    typedef eosio::multi_index<"votetally"_n, vote_tally,
        indexed_by<"byhash"_n, const_mem_fun<vote_tally, checksum256, &vote_tally::by_hash>>
    > votetally_table;

    typedef eosio::multi_index<"pendingrwd"_n, pending_reward,
        indexed_by<"bynode"_n, const_mem_fun<pending_reward, checksum256, &pending_reward::by_node>>
    > pending_rewards_table;
    typedef eosio::multi_index<"ramcredits"_n, ram_credit> ram_credits_table;
    typedef eosio::multi_index<"selfpaid"_n, self_paid> self_paid_table;
    typedef eosio::singleton<"globals"_n, global_state> globals_singleton;
    typedef eosio::singleton<"lottery"_n, lottery_config> lottery_singleton;
    typedef eosio::singleton<"rampolicy"_n, ram_policy> ram_policy_singleton;

    // ============ HELPER FUNCTIONS ============

    /**
     * @brief Who pays for the next `rows` rows this account is about to write
     *
     * Returns `get_self()` when the contract is covering them, and `account`
     * otherwise. Counts the rows as outstanding only when it returns
     * `get_self()`, so asking and not writing is not possible — every caller
     * emplaces exactly what it asked for, immediately, in the same
     * transaction, and a failure anywhere in that transaction unwinds this
     * along with everything else.
     *
     * All-or-nothing by design. A submission is two rows and they are written
     * together; letting the cap fall between them would leave an anchor the
     * contract paid for beside a tally the author did, which is both confusing
     * to reason about and a way to strand a submission half written when the
     * author has no RAM for the second half.
     *
     * @param account The account that would otherwise pay
     * @param rows    How many rows are about to be written
     * @return the name to hand to emplace()
     */
    name ram_payer_for(name account, uint32_t rows) {
        ram_policy_singleton policy_table(get_self(), get_self().value);
        auto policy = policy_table.get_or_default(ram_policy{});

        if (!policy.enabled) return account;
        if (policy.rows_outstanding + rows > policy.max_total_rows) return account;

        ram_credits_table credits(get_self(), get_self().value);
        auto credit = credits.find(account.value);

        uint32_t open = (credit == credits.end()) ? 0 : credit->rows_outstanding;
        if (open + rows > policy.rows_per_account) return account;

        if (credit == credits.end()) {
            // Paid by the contract and outside the cap — see ram_credit.
            credits.emplace(get_self(), [&](auto& c) {
                c.account = account;
                c.rows_outstanding = rows;
            });
        } else {
            credits.modify(credit, same_payer, [&](auto& c) {
                c.rows_outstanding += rows;
            });
        }

        policy.rows_outstanding += rows;
        policy_table.set(policy, get_self());

        return get_self();
    }

    /**
     * @brief Give one account's sponsored rows back when they are erased
     *
     * The other half of ram_payer_for. Called from every site that erases a
     * row the contract might have paid for, so the cap measures what is open
     * now rather than what was ever granted.
     *
     * Floors at zero rather than checking, because it is called for rows this
     * contract did not necessarily sponsor: anchors and votes written before
     * any of this existed, and rows an account paid for itself. A submission's
     * self-payment is recorded in `self_paid` and reclaim skips the call
     * entirely; a vote's is not, so clearing a self-paid vote frees a slot
     * that was never taken. That is a one-for-one trade of the voter's own
     * RAM for a row of sponsorship, repeatable only as fast as submissions
     * finalize, and not worth a second marker table to close.
     *
     * Touches only the account's own row; the global total is the caller's to
     * settle with ram_release_total.
     *
     * @param account The account whose rows are going away
     * @param rows    How many
     * @return how many were actually released
     */
    uint32_t ram_release_rows(name account, uint32_t rows) {
        ram_credits_table credits(get_self(), get_self().value);
        auto credit = credits.find(account.value);
        if (credit == credits.end() || credit->rows_outstanding == 0) return 0;

        uint32_t freed = (credit->rows_outstanding < rows) ? credit->rows_outstanding : rows;
        credits.modify(credit, same_payer, [&](auto& c) {
            c.rows_outstanding -= freed;
        });
        return freed;
    }

    /**
     * @brief Subtract from the global total, once
     *
     * Split from ram_release_rows so a caller freeing many rows can write the
     * policy singleton a single time. reclaim() erases up to a hundred votes
     * in one action, and a singleton read and write for each of them is a
     * hundred database operations spent restating the same number — enough CPU
     * to put the action's own limit in question, on the one path that exists
     * to give RAM back.
     *
     * @param freed Rows released since the last call
     */
    void ram_release_total(uint64_t freed) {
        if (freed == 0) return;

        ram_policy_singleton policy_table(get_self(), get_self().value);
        auto policy = policy_table.get_or_default(ram_policy{});
        policy.rows_outstanding = (policy.rows_outstanding < freed)
            ? 0 : policy.rows_outstanding - freed;
        policy_table.set(policy, get_self());
    }

    /**
     * @brief Release one account's rows and account for them immediately
     *
     * For callers freeing rows for a single account. See ram_release_rows and
     * ram_release_total, which reclaim() uses separately.
     */
    void ram_release(name account, uint32_t rows) {
        ram_release_total(ram_release_rows(account, rows));
    }

    /**
     * @brief Get global state and ensure contract is initialized
     */
    global_state get_globals() const {
        globals_singleton globals(get_self(), get_self().value);
        check(globals.exists(), "Contract not initialized - call init() first");
        return globals.get();
    }

    /**
     * @brief Get voting window duration based on event type
     *
     * Different event types have different voting windows to allow
     * appropriate community review time. Values are configurable via
     * setvwindows() action.
     */
    /**
     * @brief Whether a submission's voting window has shut.
     *
     * Two conditions, and both are required:
     *
     *   - the window has run, counted from the FIRST VOTE rather than from
     *     submission, so a record that waits a month for its first reader
     *     still gets a full window once it has one; and
     *   - quorum has been reached, so a window never closes on a submission
     *     too few people judged.
     *
     * There is no backstop. FINALIZE_BACKSTOP_SECONDS used to shut the window
     * regardless of turnout, and that is what dead-ended escrow: see put().
     *
     * The cost of removing it: a submission that never reaches quorum cannot
     * be finalized, so reclaim() — which requires finalization — cannot free
     * its rows until it does. That is a backlog, not a trap. Anyone wanting
     * those 896 bytes back votes on the submission; three voters and a window
     * later it resolves either way and reclaim() works.
     *
     * What remains is an asymmetry worth watching: creating a submission is
     * sponsored, clearing an unwanted one takes three people. rows_per_account
     * bounds how much one account can hold open, and accounts are not free to
     * create, so it is a queue to keep an eye on rather than a hole. Watch
     * rows_outstanding.
     *
     * @param a - The anchor.
     * @param t - Its tally.
     * @return Whether voting is over.
     */
    bool window_shut(const anchor& a, const vote_tally& t) const {
        if (a.expires_at == 0) return false;   // nobody has voted yet
        if (current_time_point().sec_since_epoch() < a.expires_at) return false;
        return (t.up_voter_count + t.down_voter_count) >= MIN_QUORUM_VOTERS;
    }

    uint32_t get_vote_window(uint8_t type) const {
        auto g = get_globals();

        if(type == 21) return g.vote_window_release;    // CREATE_RELEASE_BUNDLE
        if(type == 22) return g.vote_window_mint;       // MINT_ENTITY
        if(type == 23) return g.vote_window_resolve;    // RESOLVE_ID
        if(type == 30 || type == 31) return g.vote_window_claim; // ADD_CLAIM / EDIT_CLAIM
        if(type == 60) return g.vote_window_merge;      // MERGE_ENTITY
        return g.vote_window_default;                   // Default for other types
    }

    /**
     * @brief Get emission multiplier for event type
     *
     * Higher multipliers for more valuable contributions.
     * The logarithmic curve applies to the multiplier.
     * Values are configurable via setmults() action.
     */
    uint64_t get_multiplier(uint8_t type) const {
        auto g = get_globals();

        switch(type) {
            case 21: return g.multiplier_release;     // CREATE_RELEASE_BUNDLE
            case 22: return g.multiplier_mint;        // MINT_ENTITY
            case 23: return g.multiplier_resolve;     // RESOLVE_ID
            case 30: return g.multiplier_add_claim;   // ADD_CLAIM
            case 31: return g.multiplier_edit_claim;  // EDIT_CLAIM
            // EDIT_RELATIONSHIP shares EDIT_CLAIM's multiplier rather than
            // taking one of its own. Not because the work is worth the same —
            // correcting a member to a guest repairs several edges at once —
            // but because a new multiplier means a new field on global_state,
            // and that singleton is unpacked against the current struct. Rows
            // written before the field existed are shorter than the struct and
            // fail to read, which bricks every action that touches globals.
            // Reuse is the safe version of the same decision; a dedicated
            // multiplier belongs in a new table, with the rest of the config
            // added since.
            case 33: return g.multiplier_edit_claim;  // EDIT_RELATIONSHIP
            case 60: return g.multiplier_merge;       // MERGE_ENTITY
            default: return 0;                        // No emission (votes, likes, etc.)
        }
    }

    /**
     * @brief Check if event type requires attestation before finalization
     *
     * Returns false unconditionally and is called from nowhere. Kept as the
     * documented hook for when Respect-weighted governance lands; attest() no
     * longer writes a table, so re-enabling this means deciding where the
     * count should live rather than just flipping the return.
     */
    bool requires_attestation(uint8_t /*type*/) const {
        return false; // Attestation disabled until Respect + governance is fully implemented
    }

    /**
     * @brief Create composite key for multi-index secondary indexes
     *
     * Combines account name and checksum256 into a uint128_t key.
     */
    static uint128_t combine_keys(uint64_t a, const checksum256& b) {
        // Use first 64 bits of checksum256
        auto hash_data = b.extract_as_byte_array();
        uint64_t b_part = 0;
        for(int i = 0; i < 8; i++) {
            b_part = (b_part << 8) | hash_data[i];
        }
        return (uint128_t(a) << 64) | uint128_t(b_part);
    }

    /**
     * @brief Get authorized Fractally oracle account
     */
    name get_fractally_oracle() const {
        auto g = get_globals();
        return g.fractally_oracle;
    }

    /**
     * @brief Check if account is authorized to provide attestations
     *
     * In production, this should check against a dedicated table or
     * multisig authority.
     */
    bool is_authorized_attestor(name account) const {
        // Check if it's the Fractally oracle
        if(account == get_fractally_oracle()) return true;

        // Check if it's the designated council account (if configured)
        auto g = get_globals();
        if(g.council_account.value != 0 && account == g.council_account) return true;

        // Check Respect threshold (configurable via setparams)
        respect_table respect(get_self(), get_self().value);
        auto itr = respect.find(account.value);
        if(itr != respect.end() && itr->respect >= g.attestor_respect_threshold) {
            return true; // High Respect members can attest
        }

        return false;
    }

    /**
     * @brief Remove a vote's contribution from the tally (underflow-safe)
     */
    void tally_remove_contribution(votetally_table& tallies,
                                    votetally_table::const_iterator tally_itr,
                                    int8_t old_val, uint32_t old_weight) {
        if(old_val == 0) return; // No contribution to remove
        tallies.modify(tally_itr, same_payer, [&](auto& t) {
            if(old_val == 1) {
                t.up_weight = (t.up_weight >= old_weight) ? t.up_weight - old_weight : 0;
                t.up_voter_count = (t.up_voter_count > 0) ? t.up_voter_count - 1 : 0;
            } else if(old_val == -1) {
                t.down_weight = (t.down_weight >= old_weight) ? t.down_weight - old_weight : 0;
                t.down_voter_count = (t.down_voter_count > 0) ? t.down_voter_count - 1 : 0;
            }
        });
    }

    /**
     * @brief Add a vote's contribution to the tally
     */
    void tally_add_contribution(votetally_table& tallies,
                                 votetally_table::const_iterator tally_itr,
                                 int8_t val, uint32_t weight) {
        if(val == 0) return;
        tallies.modify(tally_itr, same_payer, [&](auto& t) {
            if(val == 1) {
                t.up_weight += weight;
                t.up_voter_count += 1;
            } else if(val == -1) {
                t.down_weight += weight;
                t.down_voter_count += 1;
            }
        });
    }

    /**
     * @brief Calculate weighted vote totals for an event (legacy scan, kept for compatibility)
     *
     * @return pair<up_votes, down_votes> weighted by Respect
     */
    std::pair<uint64_t, uint64_t> calculate_weighted_votes(const checksum256& tx_hash) const {
        votes_table votes(get_self(), get_self().value);
        auto hash_idx = votes.get_index<"byhash"_n>();

        uint64_t up_votes = 0;
        uint64_t down_votes = 0;

        // Iterate through all votes for this hash
        auto itr = hash_idx.lower_bound(tx_hash);
        while(itr != hash_idx.end() && itr->tx_hash == tx_hash) {
            if(itr->val == 1) {
                up_votes += itr->weight;
            } else if(itr->val == -1) {
                down_votes += itr->weight;
            }
            // val == 0 is neutral, doesn't count
            ++itr;
        }

        return {up_votes, down_votes};
    }

    /**
     * @brief Distribute rewards for approved submissions
     *
     * Distribution:
     * - 50% to author (configurable via approved_author_pct)
     * - 50% to voters who voted YES, distributed equally (configurable via approved_voters_pct)
     */
    void distribute_rewards_approved(name author, const checksum256& tx_hash, uint64_t total_amount) {
        if(total_amount == 0) return;

        auto g = get_globals();

        // Calculate shares based on configured ratios
        uint64_t author_share = (total_amount * g.approved_author_pct) / 10000;
        uint64_t voters_share = total_amount - author_share;

        // Distribute to voters who voted YES (equal distribution among voters)
        // Do voters first so remainder can be added to author share
        uint64_t remainder = 0;
        if (voters_share > 0) {
            remainder = distribute_to_voters(tx_hash, voters_share, true);
        }

        // Transfer to author (including any voter rounding remainder)
        uint64_t author_total = author_share + remainder;
        if (author_total > 0) {
            transfer_tokens(get_self(), author, asset(author_total, g.token_symbol),
                           "Approved submission reward");
        }
    }

    /**
     * @brief Distribute rewards for rejected submissions
     *
     * Distribution:
     * - 50% to voters who voted NO, distributed equally (configurable via rejected_voters_pct)
     * - 50% to stakers (configurable via rejected_stakers_pct)
     */
    void distribute_rewards_rejected(const checksum256& tx_hash, uint64_t total_amount,
                                    uint64_t up_votes, uint64_t down_votes) {
        if(total_amount == 0) return;

        auto g = get_globals();

        // Calculate shares based on configured ratios
        uint64_t voters_share = (total_amount * g.rejected_voters_pct) / 10000;
        uint64_t stakers_share = total_amount - voters_share;

        // Distribute to voters who voted NO (down voters, equal distribution)
        uint64_t remainder = 0;
        if (voters_share > 0) {
            remainder = distribute_to_voters(tx_hash, voters_share, false);
        }

        // Distribute to stakers (including any voter rounding remainder).
        //
        // Whatever has no recipient becomes the contract's. It is already in
        // the contract's balance — put() minted the escrow to get_self() —
        // so nothing is transferred here; the counter is what turns an
        // unaccountable part of that balance into a spendable one. Without
        // it a rejected submission with no stakers left half its escrow
        // sitting here with nothing recording that it had, and spendtreas
        // with no way to know how much it was allowed to move.
        if (stakers_share + remainder > 0) {
            uint64_t unclaimed = distribute_to_stakers(stakers_share + remainder);
            if (unclaimed > 0) {
                globals_singleton globals(get_self(), get_self().value);
                auto gs = get_globals();
                gs.treasury += unclaimed;
                globals.set(gs, get_self());
            }
        }
    }

    /**
     * @brief Distribute rewards to voters equally (not weighted by Respect)
     *
     * Each voter receives an equal share of the total amount, regardless of their
     * Respect value. This provides fair compensation for voting participation.
     *
     * Uses checks-effects-interactions pattern to prevent reentrancy:
     * 1. Count voters
     * 2. Calculate equal shares
     * 3. Issue all tokens (external calls)
     *
     * @param tx_hash - Event hash to distribute rewards for
     * @param total_amount - Total amount to distribute
     * @param up_voters_only - If true, distribute only to YES voters; if false, only to NO voters
     * @return Remainder amount not distributed (due to integer division)
     */
    uint64_t distribute_to_voters(const checksum256& tx_hash, uint64_t total_amount, bool up_voters_only) {
        if(total_amount == 0) return 0;

        auto g = get_globals();
        votes_table votes(get_self(), get_self().value);
        auto hash_idx = votes.get_index<"byhash"_n>();

        // Determine which vote value we're looking for (+1 for up voters, -1 for down voters)
        int8_t target_vote = up_voters_only ? 1 : -1;

        // First pass: count target voters
        uint32_t voter_count = 0;
        auto itr = hash_idx.lower_bound(tx_hash);
        while(itr != hash_idx.end() && itr->tx_hash == tx_hash) {
            if(itr->val == target_vote) {
                voter_count++;
            }
            ++itr;
        }

        if(voter_count == 0) return total_amount;

        // Calculate equal share per voter
        uint64_t share_per_voter = total_amount / voter_count;
        if(share_per_voter == 0) return total_amount;

        // Calculate remainder (total - distributed)
        uint64_t distributed = share_per_voter * voter_count;
        uint64_t remainder = total_amount - distributed;

        // Second pass: collect all voters (avoid reentrancy)
        std::vector<name> voters;
        itr = hash_idx.lower_bound(tx_hash);
        while(itr != hash_idx.end() && itr->tx_hash == tx_hash) {
            if(itr->val == target_vote) {
                voters.push_back(itr->voter);
            }
            ++itr;
        }

        // Third pass: execute all token transfers from escrow (external calls last)
        std::string memo = up_voters_only ? "YES vote reward" : "NO vote reward";
        for(const auto& voter : voters) {
            transfer_tokens(get_self(), voter, asset(share_per_voter, g.token_symbol), memo);
        }

        return remainder;
    }

    /**
     * @brief Distribute rewards to all stakers proportionally
     *
     * Records pending rewards for stakers based on their stake proportion.
     * Stakers must call claimreward() or claimall() to collect rewards.
     *
     * IMPLEMENTATION:
     * 1. Calculate total staked across all nodes
     * 2. For each node, calculate its share of total rewards
     * 3. For each staker on the node, record their proportional pending reward
     * 4. Stakers claim rewards on-demand via claimreward()/claimall() actions
     *
     * SCALABILITY:
     * This approach scales well because:
     * - Rewards are recorded lazily (only when submissions are rejected)
     * - Claiming is on-demand (doesn't require iterating all stakers)
     * - No CPU limit issues (each finalize() only processes relevant stakers)
     */
    uint64_t distribute_to_stakers(uint64_t total_amount) {
        if(total_amount == 0) return 0;

        auto g = get_globals();
        nodeagg_table aggregates(get_self(), get_self().value);

        // Calculate total staked across all nodes
        uint64_t total_staked = 0;
        for(auto itr = aggregates.begin(); itr != aggregates.end(); ++itr) {
            total_staked += itr->total.amount;
        }

        // Nobody has staked anything. This used to return and leave the
        // tokens in the contract's balance unrecorded; now the caller is told
        // so it can credit them to the treasury.
        if(total_staked == 0) return total_amount;

        // What this function could not place: the whole amount above, each
        // node whose share rounds to nothing, and each staker share too small
        // to be worth opening a row for. Each was previously dropped in
        // silence.
        uint64_t unplaced = total_amount;

        staker_nodes_table staker_nodes(get_self(), get_self().value);
        auto node_idx = staker_nodes.get_index<"bynode"_n>();

        // Distribute proportionally to each node's stakers
        for(auto node_itr = aggregates.begin(); node_itr != aggregates.end(); ++node_itr) {
            // Calculate this node's share of total rewards (use 128-bit to prevent overflow)
            uint64_t node_share = (static_cast<uint128_t>(total_amount) * node_itr->total.amount) / total_staked;
            if(node_share == 0) continue;   // stays in `unplaced`

            uint64_t node_total = node_itr->total.amount;

            // Iterate all stakers on this node
            auto staker_itr = node_idx.lower_bound(node_itr->node_id);
            while(staker_itr != node_idx.end() && staker_itr->node_id == node_itr->node_id) {
                // Calculate this staker's share of node rewards (proportional to their stake)
                uint64_t staker_share = (static_cast<uint128_t>(node_share) * staker_itr->amount.amount) / node_total;
                if(staker_share > 0) {
                    // Record pending reward for this staker
                    pending_rewards_table pending(get_self(), staker_itr->account.value);
                    auto pending_by_node = pending.get_index<"bynode"_n>();
                    auto pending_itr = pending_by_node.find(node_itr->node_id);

                    asset reward = asset(staker_share, g.token_symbol);

                    // Topping up an existing row is free; opening a new one is
                    // not, and the contract pays. See MIN_PENDING_REWARD.
                    if (pending_itr == pending_by_node.end()
                        && staker_share < MIN_PENDING_REWARD) {
                        ++staker_itr;
                        continue;   // stays in `unplaced`
                    }

                    unplaced -= staker_share;

                    if (pending_itr == pending_by_node.end()) {
                        // New pending reward
                        pending.emplace(get_self(), [&](auto& p) {
                            p.id = pending.available_primary_key();
                            p.node_id = node_itr->node_id;
                            p.amount = reward;
                            p.earned_at = current_time_point();
                            p.last_updated = current_time_point();
                        });

                    } else {
                        // Add to existing pending reward
                        pending.modify(pending.iterator_to(*pending_itr), get_self(), [&](auto& p) {
                            p.amount += reward;
                            p.last_updated = current_time_point();
                        });
                    }
                }
                ++staker_itr;
            }
        }

        return unplaced;
    }

    /**
     * @brief Transfer tokens using inline action to token contract
     */
    void transfer_tokens(name from, name to, asset quantity, const std::string& memo) {
        auto g = get_globals();

        action(
            permission_level{from, "active"_n},
            g.token_contract,
            "transfer"_n,
            std::make_tuple(from, to, quantity, memo)
        ).send();
    }

    /**
     * @brief Issue new tokens to an account
     */
    void issue_tokens(name to, uint64_t amount, const std::string& memo) {
        if(amount == 0) return;

        auto g = get_globals();
        check(amount <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max()),
              "Issue amount exceeds int64 maximum");
        asset quantity = asset(static_cast<int64_t>(amount), g.token_symbol);

        action(
            permission_level{get_self(), "active"_n},
            g.token_contract,
            "issue"_n,
            std::make_tuple(to, quantity, memo)
        ).send();
    }

    /**
     * @brief Convert checksum256 to hex string
     */
    std::string checksum_to_hex(const checksum256& hash) const {
        auto hash_data = hash.extract_as_byte_array();
        const char* hex_chars = "0123456789abcdef";
        std::string result;
        result.reserve(64);

        for(size_t i = 0; i < hash_data.size(); i++) {
            result += hex_chars[(hash_data[i] >> 4) & 0xF];
            result += hex_chars[hash_data[i] & 0xF];
        }

        return result;
    }

    /**
     * @brief Emit anchor event for off-chain indexers
     *
     * Sends an inline notification action that indexers can monitor.
     * This allows off-chain systems to track new anchors in real-time.
     *
     * @param author - Account that created the anchor
     * @param type - Event type code
     * @param hash - SHA256 hash of the event
     * @param anchor_id - Auto-incrementing anchor ID
     * @param submission_number - Global submission counter
     */
    void emit_anchor_event(name author, uint8_t type, checksum256 hash,
                          uint64_t anchor_id, uint64_t submission_number) {
        action(
            permission_level{get_self(), "active"_n},
            get_self(),
            "anchorevent"_n,
            std::make_tuple(author, type, hash, anchor_id, submission_number)
        ).send();
    }

    /**
     * @brief Validate that a contract implements the eosio.token interface
     *
     * Checks if the specified account is a valid token contract by attempting
     * to read the stat table. This prevents initialization with incorrect contracts.
     *
     * @param token_contract - Account to validate as token contract
     */
    void validate_token_contract(name token_contract, symbol token_sym) {
        // Define the stat table structure (from eosio.token standard)
        struct [[eosio::table]] currency_stats {
            asset    supply;
            asset    max_supply;
            name     issuer;

            uint64_t primary_key() const { return supply.symbol.code().raw(); }
        };

        typedef eosio::multi_index<"stat"_n, currency_stats> stats;

        // Access the stat table scoped by the symbol code
        stats statstable(token_contract, token_sym.code().raw());

        auto itr = statstable.find(token_sym.code().raw());
        check(itr != statstable.end(),
              "Token " + token_sym.code().to_string() +
              " not created on token contract - run deploy-token.sh first");

        // Validate symbol and precision match exactly
        check(itr->max_supply.symbol == token_sym,
              "Token symbol/precision mismatch: expected " +
              std::to_string(token_sym.precision()) + "," + token_sym.code().to_string());

        // CRITICAL: Issuer must be this Polaris contract for inline issue authorization
        check(itr->issuer == get_self(),
              "Token issuer must be this contract account - token was created with wrong issuer");
    }

    /**
     * @brief Read token balance from an eosio.token-compatible accounts table
     */
    asset get_token_balance(name token_contract, name owner, symbol_code sym) const {
        struct [[eosio::table]] account {
            asset balance;
            uint64_t primary_key() const { return balance.symbol.code().raw(); }
        };
        typedef eosio::multi_index<"accounts"_n, account> accounts_table;

        accounts_table accts(token_contract, owner.value);
        auto itr = accts.find(sym.raw());
        if (itr == accts.end()) {
            // No row means zero balance; construct zero asset with configured symbol
            auto g = get_globals();
            return asset(0, g.token_symbol);
        }
        return itr->balance;
    }
};
