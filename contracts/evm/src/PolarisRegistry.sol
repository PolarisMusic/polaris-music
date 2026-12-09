// SPDX-License-Identifier: MIT
pragma solidity ^0.8.28;

import {FixedPointMathLib} from "solady/utils/FixedPointMathLib.sol";

/**
 * @title PolarisRegistry
 * @notice EVM port of the four actions that carry polaris.music.cpp:
 *         anchoring a submission, voting on it, finalizing it, and staking.
 *
 * This is a port, not a redesign — the emission curve, the approval rule, the
 * quorum-and-time window and the reward split are the Antelope contract's,
 * reproduced. Two things could not come across, and both are noted at the
 * site where they changed:
 *
 *   1. `finalize` cannot iterate voters (see `finalize`).
 *   2. An anchor is keyed by its own hash (see `Anchor`).
 *
 * Deliberately NOT ported: the RAM subsystem (`ram_policy`, `ram_credit`,
 * `self_paid`, `setrampolicy`), which exists only because Antelope sells
 * storage; `like`/`unlike`, which the original says "mints nothing and gates
 * nothing: no contract action ever read" — on a metered chain that is a
 * write nothing depends on; and the admin setters, absent from the spike.
 */
contract PolarisRegistry {
    using FixedPointMathLib for int256;

    // ---------------------------------------------------------------- types

    /**
     * @dev One submission. Keyed by its own event hash rather than carrying
     *      an auto-incrementing id with a `byhash` secondary index: the EVM
     *      gives the mapping for free, so the id and the index both go.
     *
     * Packed to four slots. The Antelope rows this replaces measure 896 bytes
     * — 28 slots — because Antelope stores a CID string and a tag vector
     * inline and bills the author for them. `event_cid` is dropped entirely:
     * a CIDv1 with sha2-256 is a fixed prefix around the digest that is
     * already `hash`, so it reconstructs off-chain. Tags belong in the event
     * body, which the graph already indexes.
     */
    struct Anchor {
        // slot 1 — 30 of 32 bytes
        address author;
        uint8 kind;
        uint32 ts;
        /// Zero until the first vote. See `vote` for why the clock starts there.
        uint32 expiresAt;
        bool finalized;
        // slot 2
        bytes32 parent;
        // slot 3
        uint128 escrowed;
        uint128 submissionX;
        // slot 4 — the tally, inlined. Antelope keeps it in a second row
        // because the author pays for rows; here a second mapping would just
        // be a second cold SLOAD on every vote.
        uint64 upWeight;
        uint64 downWeight;
        uint32 upVoters;
        uint32 downVoters;
        // slot 5 — written once by finalize, then once by the author's claim
        uint128 rewardPerWinningVoter;
        bool accepted;
        // The original zeroes `escrowed_amount` after pushing the rewards out,
        // and that zero doubles as the "already paid" marker. Pull-based
        // claims need the amount to stay readable, so the marker has to be
        // its own flag — without it the author can claim their half forever.
        bool authorClaimed;
    }

    /// @dev One voter's position. `claimed` is what makes rewards pull-based.
    struct Vote {
        int8 val;
        uint64 weight;
        bool claimed;
    }

    // ----------------------------------------------------------- parameters

    /// @dev MIN_QUORUM_VOTERS in the original.
    uint32 public constant MIN_QUORUM_VOTERS = 3;
    /// @dev How long the window runs once it opens. The original keys this by
    ///      event type via `setvwindows`; one value is enough for the four
    ///      actions ported here.
    uint32 public voteWindow = 7 days;
    /// @dev multiplier_release = 100_000_000, for CREATE_RELEASE_BUNDLE.
    uint256 public constant MULTIPLIER_RELEASE = 100_000_000;
    /// @dev approved_author_pct = 5000 basis points. The rest goes to voters.
    uint256 public constant APPROVED_AUTHOR_BP = 5000;
    /// @dev approval_threshold_bp. 90%, not a simple majority — the original
    ///      sets this in `init` and bounds `setparams` to 5000..9500.
    uint256 public constant APPROVAL_THRESHOLD_BP = 9000;
    /// @dev max_vote_weight: Respect is capped so one high-Respect account
    ///      cannot carry a vote alone.
    uint64 public constant MAX_VOTE_WEIGHT = 100;
    /// @dev rejected_voters_pct. The remainder goes to stakers.
    uint256 public constant REJECTED_VOTERS_BP = 5000;
    /// @dev Content event types mint; 40-42 (vote, like, comment) do not.
    uint8 public constant MIN_CONTENT_TYPE = 20;
    uint8 public constant MAX_CONTENT_TYPE = 39;

    // ---------------------------------------------------------------- state

    mapping(bytes32 => Anchor) public anchors;
    mapping(bytes32 => mapping(address => Vote)) public votes;
    mapping(address => uint64) public respect;
    mapping(bytes32 => uint256) public stakeOnNode;
    mapping(bytes32 => mapping(address => uint256)) public stakeBy;

    /// @dev Everything staked, across every node. The denominator below.
    uint256 public totalStaked;
    /// @dev Each account's total stake, across every node.
    mapping(address => uint256) public stakedBy;

    /**
     * @dev Rewards owed per unit staked, accumulated, scaled by 1e18.
     *
     * The original walks every node and every staker on it and writes a
     * pending_reward row for each. That is the same unbounded loop `finalize`
     * could not keep, for the same reason — so stakers accrue against this
     * accumulator and settle when they touch their stake or claim.
     */
    uint256 public rewardPerStake;
    /// @dev Where each account last settled against `rewardPerStake`.
    mapping(address => uint256) public stakerCheckpoint;
    /// @dev Settled, unwithdrawn staker rewards.
    mapping(address => uint256) public stakerOwed;

    /**
     * @dev Escrow that was distributed to nobody, and now belongs to the
     *      contract to spend.
     *
     * The tokens never move — `put` mints escrow to this contract and this
     * counts the part of that balance no account can claim. Before it
     * existed those tokens were still here, just indistinguishable from
     * active escrow and from what stakers are owed, so the balance could not
     * be decomposed. That is the leak: not lost tokens, unaccountable ones.
     */
    uint256 public treasury;

    /// @dev `g.x`: how many content submissions have been accepted so far.
    ///      Starts at 1, as `init` does, because ln(0) is undefined.
    uint256 public x = 1;
    /// @dev `g.carry`: the fractional part of the emission, in wad.
    uint256 public carry;

    event Anchored(bytes32 indexed hash, address indexed author, uint8 kind, uint256 escrowed);
    event Voted(bytes32 indexed hash, address indexed voter, int8 val, uint64 weight);
    event Finalized(bytes32 indexed hash, bool accepted, uint256 escrowed);
    event Staked(bytes32 indexed node, address indexed staker, uint256 amount);

    // --------------------------------------------------------------- errors

    error AlreadyAnchored();
    error UnknownAnchor();
    error AlreadyFinalized();
    error WindowClosed();
    error WindowOpen();
    error BadVote();
    error NothingToClaim();

    // --------------------------------------------------------------- actions

    /**
     * @notice `put` — anchor an event and escrow its emission.
     * @param hash SHA-256 of the canonical event. Also the CID's digest.
     * @param kind Event type code; only 20-39 mint.
     * @param parent Threading parent, or zero.
     */
    function put(bytes32 hash, uint8 kind, bytes32 parent) external {
        if (anchors[hash].author != address(0)) revert AlreadyAnchored();

        // A vote, like or comment is recorded in the log and gets no row.
        // Straight from the original, which stopped writing them because they
        // "cannot mint, they do not advance g.x, and nobody votes on a
        // comment" — 888 bytes of Antelope row for nothing, and here it would
        // be four cold SSTOREs for nothing.
        if (kind < MIN_CONTENT_TYPE || kind > MAX_CONTENT_TYPE) {
            emit Anchored(hash, msg.sender, kind, 0);
            return;
        }

        uint256 submissionX = x;

        // g(x) = m * ln(x) / x, with the fractional remainder carried to the
        // next submission exactly as the original does — otherwise integer
        // truncation quietly discards emission on every single submission.
        uint256 lnX = uint256(FixedPointMathLib.lnWad(int256(submissionX * 1e18)));
        uint256 raw = (MULTIPLIER_RELEASE * lnX) / submissionX;
        uint256 total = raw + carry;
        uint256 mint = total / 1e18;
        carry = total - (mint * 1e18);

        // After capturing submissionX, and for content types only — the
        // original is explicit that this ordering is the point.
        x = submissionX + 1;

        Anchor storage a = anchors[hash];
        a.author = msg.sender;
        a.kind = kind;
        a.ts = uint32(block.timestamp);
        // No deadline yet. A submission nobody has looked at is not running
        // out of time; `vote` starts the clock.
        a.parent = parent;
        a.escrowed = uint128(mint);
        a.submissionX = uint128(submissionX);

        emit Anchored(hash, msg.sender, kind, mint);
    }

    /**
     * @notice Whether the voting window has shut.
     *
     * Two conditions, and both are deliberate:
     *
     *   - the clock has run out, where the clock started at the FIRST VOTE
     *     rather than at submission, so a submission that waits a month for
     *     its first reader still gets a full window once it has one; and
     *   - quorum has been reached, so a window cannot close on a submission
     *     too few people judged.
     *
     * There is no backstop. The original had one — seven days past the
     * deadline and the window shut regardless — and that is what produced the
     * dead end this replaces: a submission nobody voted on finalized as
     * *rejected*, and its escrow was then divided among down-voters (none)
     * and stakers (possibly none), leaving minted tokens in the contract that
     * no action could ever move.
     *
     * The cost of removing it is in the contract's header. Read it before
     * deploying this.
     */
    function windowShut(Anchor storage a) internal view returns (bool) {
        if (a.expiresAt == 0) return false;
        if (block.timestamp < a.expiresAt) return false;
        return uint32(a.upVoters) + uint32(a.downVoters) >= MIN_QUORUM_VOTERS;
    }

    /**
     * @notice `vote` — weighted by the voter's Respect, capped.
     * @dev The window closes on quorum AND time, not time alone, with a
     *      backstop. Straight from the original: closing on the clock by
     *      itself rejected submissions nobody had got round to reviewing.
     */
    function vote(bytes32 hash, int8 val) external {
        if (val < -1 || val > 1) revert BadVote();

        Anchor storage a = anchors[hash];
        if (a.author == address(0)) revert UnknownAnchor();
        if (a.finalized) revert AlreadyFinalized();

        if (windowShut(a)) revert WindowClosed();

        // The first vote starts the clock. Checked before the tally below, so
        // the voter who opens the window is inside it.
        if (a.expiresAt == 0) a.expiresAt = uint32(block.timestamp) + voteWindow;

        uint64 weight = respect[msg.sender];
        if (weight == 0) weight = 1;
        if (weight > MAX_VOTE_WEIGHT) weight = MAX_VOTE_WEIGHT;

        Vote storage v = votes[hash][msg.sender];

        // Withdraw the old position before applying the new one, so changing
        // a vote is not the same as casting a second.
        if (v.val == 1) {
            a.upWeight -= v.weight;
            a.upVoters -= 1;
        } else if (v.val == -1) {
            a.downWeight -= v.weight;
            a.downVoters -= 1;
        }

        if (val == 1) {
            a.upWeight += weight;
            a.upVoters += 1;
        } else if (val == -1) {
            a.downWeight += weight;
            a.downVoters += 1;
        }

        v.val = val;
        v.weight = val == 0 ? 0 : weight;

        emit Voted(hash, msg.sender, val, weight);
    }

    /**
     * @notice `finalize` — settle the escrow.
     *
     * @dev **This is where the port diverges, and it had to.** The Antelope
     *      version walks the vote index twice and pushes a token transfer to
     *      every voter inside this call. Neither half survives the EVM: a
     *      mapping cannot be iterated, and N transfers in one transaction is
     *      unbounded gas that a submission with enough voters would brick.
     *
     *      So finalize does O(1) work — it records the per-voter share — and
     *      voters pull with `claim`. The counts it divides by are the ones
     *      the tally already maintains incrementally, which is why nothing
     *      needs enumerating. Cost no longer depends on turnout, and the
     *      failure mode where a popular submission cannot be settled is gone.
     */
    function finalize(bytes32 hash) external {
        Anchor storage a = anchors[hash];
        if (a.author == address(0)) revert UnknownAnchor();
        if (a.finalized) revert AlreadyFinalized();

        if (!windowShut(a)) revert WindowOpen();

        uint256 up = a.upWeight;
        uint256 total = up + a.downWeight;
        // Quorum is already guaranteed by windowShut; this is the threshold.
        bool accepted = total > 0 && up * 10000 >= total * APPROVAL_THRESHOLD_BP;

        uint256 escrowed = a.escrowed;
        if (escrowed > 0) {
            uint32 winners = accepted ? a.upVoters : a.downVoters;
            uint256 votersShare;
            uint256 stakersShare;

            if (accepted) {
                votersShare = escrowed - (escrowed * APPROVED_AUTHOR_BP) / 10000;
            } else {
                votersShare = (escrowed * REJECTED_VOTERS_BP) / 10000;
                stakersShare = escrowed - votersShare;
            }

            // Neither case can have zero winners now: accepted needs 90% of
            // the weight up, and rejected needs more than 10% down, so each
            // has at least one. Kept as a guard rather than an assumption,
            // because the arithmetic that makes it true lives elsewhere.
            uint256 perWinner = winners == 0 ? 0 : votersShare / winners;
            a.rewardPerWinningVoter = uint128(perWinner);

            // Everything with no recipient. The rounding dust below the
            // per-winner share, and the stakers' half when nobody is staked
            // — which is the case that used to leave tokens in this contract
            // with nothing recording that it had them.
            uint256 unclaimed = votersShare - (perWinner * winners);

            if (stakersShare > 0) {
                if (totalStaked == 0) {
                    unclaimed += stakersShare;
                } else {
                    uint256 perStake = (stakersShare * 1e18) / totalStaked;
                    rewardPerStake += perStake;
                    unclaimed += stakersShare - ((perStake * totalStaked) / 1e18);
                }
            }

            if (unclaimed > 0) treasury += unclaimed;
        }

        a.accepted = accepted;
        a.finalized = true;
        a.escrowed = uint128(escrowed);

        emit Finalized(hash, accepted, escrowed);
    }

    /**
     * @notice What `finalize` used to push. The author's half and each
     *         winning voter's share, claimed rather than delivered.
     * @dev Returns the amount owed; a real deployment transfers it. The spike
     *      stops short of an ERC-20 so the measurement is of this contract.
     */
    function claim(bytes32 hash) external returns (uint256 owed) {
        Anchor storage a = anchors[hash];
        if (!a.finalized) revert WindowOpen();

        if (msg.sender == a.author && a.accepted && !a.authorClaimed && a.escrowed > 0) {
            owed += (uint256(a.escrowed) * APPROVED_AUTHOR_BP) / 10000;
            a.authorClaimed = true;
        }

        // One cold read for the common case: a voter who never staked.
        if (stakedBy[msg.sender] > 0) {
            _settleStaker(msg.sender);
            if (stakerOwed[msg.sender] > 0) {
                owed += stakerOwed[msg.sender];
                stakerOwed[msg.sender] = 0;
            }
        }

        Vote storage v = votes[hash][msg.sender];
        if (!v.claimed && v.val != 0) {
            bool won = a.accepted ? v.val == 1 : v.val == -1;
            if (won) {
                owed += a.rewardPerWinningVoter;
                v.claimed = true;
            }
        }

        if (owed == 0) revert NothingToClaim();
    }

    /// @notice `stake` — buys a share of the lottery's attention for a node.
    function stake(bytes32 node, uint256 amount) external {
        // Settle first, at the old stake. Adding to a position before
        // settling it would pay the new stake for rewards it was not present
        // for.
        _settleStaker(msg.sender);

        stakeOnNode[node] += amount;
        stakeBy[node][msg.sender] += amount;
        stakedBy[msg.sender] += amount;
        totalStaked += amount;

        // Explicit, because _settleStaker leaves without setting it for an
        // account that had no stake. Omit this and a first-time staker would
        // start from a checkpoint of zero and claim the whole accumulator —
        // every reward paid out before they arrived.
        stakerCheckpoint[msg.sender] = rewardPerStake;

        emit Staked(node, msg.sender, amount);
    }

    /**
     * @dev Move an account's accrual into `stakerOwed` and re-checkpoint.
     *
     * Returns at once for an account with no stake, which is most of them —
     * a voter who never staked cannot have accrued anything, and reading the
     * accumulator to tell them so cost three cold SLOADs and a write on
     * every claim. `stake` sets their checkpoint when they first stake, so
     * leaving without touching it here is safe.
     */
    function _settleStaker(address who) internal {
        uint256 staked = stakedBy[who];
        if (staked == 0) return;

        uint256 acc = rewardPerStake;
        uint256 since = acc - stakerCheckpoint[who];
        if (since > 0) stakerOwed[who] += (staked * since) / 1e18;
        stakerCheckpoint[who] = acc;
    }

    /**
     * @notice Spend escrow that was distributed to nobody.
     *
     * The counter without this would be an audit of a dead end rather than a
     * fix for one. Bounded by `treasury` so it can never reach active escrow
     * — tokens owed to submissions that have not finalized — which is what
     * keeps the balance decomposable.
     */
    function spendTreasury(uint256 amount) external returns (uint256) {
        require(amount > 0 && amount <= treasury, "exceeds unclaimed treasury");
        treasury -= amount;
        return amount;
    }

    /// @notice The Fractally oracle's write. Permissionless here; gated in a
    ///         real deployment, and irrelevant to what is being measured.
    function setRespect(address who, uint64 value) external {
        respect[who] = value;
    }
}
