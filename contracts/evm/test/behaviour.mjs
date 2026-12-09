/**
 * Does the port behave like polaris.music.cpp?
 *
 * The gas harness exercises the happy path and found two bugs by accident —
 * the first submission escrowing nothing, and an author able to claim their
 * half repeatedly. That is the argument for this file: gas numbers measure a
 * contract, they do not check it.
 *
 * Each test names the behaviour of the original it is holding the port to.
 */
import { deploy, encode, hash, ZERO } from './harness.mjs';
import { bytesToHex } from '@ethereumjs/util';

const WINDOW = 7 * 24 * 60 * 60;
const AFTER = BigInt(WINDOW + 60);
const RELEASE = 21;
const LIKE = 41;

let passed = 0;
const failures = [];

async function test(name, fn) {
    try {
        await fn(await deploy());
        passed += 1;
        console.log(`  ok   ${name}`);
    } catch (error) {
        failures.push({ name, error });
        console.log(`  FAIL ${name}\n         ${error.message}`);
    }
}

function eq(actual, expected, what) {
    if (actual !== expected) throw new Error(`${what}: expected ${expected}, got ${actual}`);
}

const put = (c, who, seed, kind = RELEASE) =>
    c.must(who, encode("put(bytes32,uint8,bytes32)", hash(seed), kind, ZERO));
const vote = (c, who, seed, val, opts) =>
    c.call(who, encode('vote(bytes32,int8)', hash(seed), val), opts);

/** The escrow a submission is holding, read off the public anchor getter. */
async function escrowOf(c, seed) {
    const r = await c.must(c.accounts[0], encode('anchors(bytes32)', hash(seed)));
    // (author, kind, ts, expiresAt, finalized, parent, escrowed, submissionX, ...)
    const words = [];
    for (let i = 0; i < r.returned.length; i += 32) words.push(BigInt(bytesToHex(r.returned.slice(i, i + 32))));
    return words[6];
}

console.log('\nthe window');

await test('the test window matches the contract\u2019s', async (c) => {
    eq(await c.read('voteWindow()'), BigInt(WINDOW), 'voteWindow');
});

console.log('\nemission');

await test('the first submission mints nothing, because x starts at 1 and ln(1) is 0', async (c) => {
    await put(c, c.accounts[0], 'a');
    eq(await escrowOf(c, 'a'), 0n, 'escrow');
});

await test('the second mints, and x has advanced', async (c) => {
    await put(c, c.accounts[0], 'a');
    await put(c, c.accounts[0], 'b');
    eq(await c.read('x()'), 3n, 'x');
    if (await escrowOf(c, 'b') === 0n) throw new Error('second submission escrowed nothing');
});

await test('emission matches m*ln(x)/x to the unit', async (c) => {
    await put(c, c.accounts[0], 'a');          // x: 1 -> 2, mints 0
    await put(c, c.accounts[0], 'b');          // x: 2 -> 3, mints at x=2
    // 100_000_000 * ln(2) / 2 = 34657359.02..., and the carry keeps the rest.
    const expected = BigInt(Math.floor(100_000_000 * Math.log(2) / 2));
    const actual = await escrowOf(c, 'b');
    if (actual < expected - 1n || actual > expected + 1n) {
        throw new Error(`escrow ${actual} is not within 1 of ${expected}`);
    }
});

await test('the carry is added back, not merely recorded', async (c) => {
    // The first version of this test asserted carry() was non-zero, and a
    // mutant that dropped `raw + carry` passed it — the remainder was still
    // being written, just never spent. What only the carry can produce is a
    // submission minting one unit MORE than its own bare floor, which is what
    // this looks for.
    let sawRollover = false;
    for (let i = 1; i <= 40; i++) {
        const x = i;                       // the x this submission mints at
        await put(c, c.accounts[0], 's' + i);
        const minted = await escrowOf(c, 's' + i);
        // mint is ~1e8 scale, comfortably inside double precision.
        const bare = BigInt(Math.floor(100_000_000 * Math.log(x) / x));
        if (minted === bare + 1n) sawRollover = true;
        if (minted !== bare && minted !== bare + 1n) {
            throw new Error(`x=${x}: minted ${minted}, expected ${bare} or ${bare + 1n}`);
        }
    }
    if (!sawRollover) {
        throw new Error('no submission ever minted the carried unit; the remainder is being discarded');
    }
});

await test('a like mints nothing and does not advance x', async (c) => {
    await put(c, c.accounts[0], 'a');
    const before = await c.read('x()');
    await put(c, c.accounts[0], 'L', LIKE);
    eq(await c.read('x()'), before, 'x after a like');
    eq(await escrowOf(c, 'L'), 0n, 'like escrow');
});

await test('the same hash cannot be anchored twice', async (c) => {
    await put(c, c.accounts[0], 'a');
    const again = await c.call(c.accounts[0], encode("put(bytes32,uint8,bytes32)", hash('a'), RELEASE, ZERO));
    eq(again.reason, 'AlreadyAnchored', 'revert');
});

console.log('\nvoting');

await test('Respect sets the weight, and the cap bounds it', async (c) => {
    await put(c, c.accounts[0], 'a');
    await put(c, c.accounts[0], 'b');
    await c.must(c.accounts[0], encode('setRespect(address,uint64)', bytesToHex(c.accounts[1].bytes), 999999));
    await vote(c, c.accounts[1], 'b', 1);
    // MAX_VOTE_WEIGHT is 100; 999999 Respect must not buy 999999 weight.
    const r = await c.must(c.accounts[0], encode('anchors(bytes32)', hash('b')));
    const words = [];
    for (let i = 0; i < r.returned.length; i += 32) words.push(BigInt(bytesToHex(r.returned.slice(i, i + 32))));
    eq(words[8], 100n, 'upWeight');
});

await test('a voter with no Respect still counts, with weight 1', async (c) => {
    await put(c, c.accounts[0], 'a');
    await put(c, c.accounts[0], 'b');
    await vote(c, c.accounts[5], 'b', 1);
    const r = await c.must(c.accounts[0], encode('anchors(bytes32)', hash('b')));
    const words = [];
    for (let i = 0; i < r.returned.length; i += 32) words.push(BigInt(bytesToHex(r.returned.slice(i, i + 32))));
    eq(words[8], 1n, 'upWeight');
});

await test('changing a vote moves the weight instead of adding to it', async (c) => {
    await put(c, c.accounts[0], 'a');
    await put(c, c.accounts[0], 'b');
    await vote(c, c.accounts[5], 'b', 1);
    await vote(c, c.accounts[5], 'b', -1);
    const r = await c.must(c.accounts[0], encode('anchors(bytes32)', hash('b')));
    const words = [];
    for (let i = 0; i < r.returned.length; i += 32) words.push(BigInt(bytesToHex(r.returned.slice(i, i + 32))));
    eq(words[8], 0n, 'upWeight after switching away');
    eq(words[9], 1n, 'downWeight');
    eq(words[10], 0n, 'upVoters');
    eq(words[11], 1n, 'downVoters');
});

await test('a vote outside -1..1 is refused', async (c) => {
    await put(c, c.accounts[0], 'a');
    const r = await vote(c, c.accounts[5], 'a', 2);
    eq(r.reason, 'BadVote', 'revert');
});

await test('voting on an unknown anchor is refused', async (c) => {
    const r = await vote(c, c.accounts[5], 'nope', 1);
    eq(r.reason, 'UnknownAnchor', 'revert');
});

await test('the window shuts only when the clock has run AND quorum is met', async (c) => {
    // The two halves are tested separately below — quorum without the clock,
    // and the clock without quorum. This is the conjunction: both satisfied.
    await put(c, c.accounts[0], 'a');
    await put(c, c.accounts[0], 'b');
    for (let i = 5; i < 8; i++) await vote(c, c.accounts[i], 'b', 1);
    const shut = await vote(c, c.accounts[8], 'b', 1, { at: AFTER });
    eq(shut.reason, 'WindowClosed', 'a vote once both conditions are met');
});

console.log('\nfinalize and claims');

/** A submission with escrow, three up-votes, finalized. */
async function settled(c, { upVotes = 3, downVotes = 0 } = {}) {
    await put(c, c.accounts[0], 'a');
    await put(c, c.accounts[0], 'b');
    for (let i = 0; i < upVotes; i++) await vote(c, c.accounts[5 + i], 'b', 1);
    for (let i = 0; i < downVotes; i++) await vote(c, c.accounts[30 + i], 'b', -1);
    await c.must(c.accounts[0], encode('finalize(bytes32)', hash('b')), { at: AFTER });
}

await test('finalize is refused while the window is open', async (c) => {
    await put(c, c.accounts[0], 'a');
    await put(c, c.accounts[0], 'b');
    const r = await c.call(c.accounts[0], encode('finalize(bytes32)', hash('b')));
    eq(r.reason, 'WindowOpen', 'revert');
});

await test('finalize cannot run twice', async (c) => {
    await settled(c);
    const again = await c.call(c.accounts[0], encode('finalize(bytes32)', hash('b')), { at: AFTER });
    eq(again.reason, 'AlreadyFinalized', 'revert');
});

await test('the author can claim their half', async (c) => {
    await settled(c);
    const r = await c.call(c.accounts[0], encode('claim(bytes32)', hash('b')));
    if (!r.ok) throw new Error(`author could not claim: ${r.reason}`);
});

await test('and cannot claim it twice', async (c) => {
    // The bug the gas harness walked straight past: the original zeroes
    // escrowed_amount after pushing, and that zero is the paid marker. Pull
    // claims need the amount to stay readable, so the marker is its own flag.
    await settled(c);
    await c.must(c.accounts[0], encode('claim(bytes32)', hash('b')));
    const again = await c.call(c.accounts[0], encode('claim(bytes32)', hash('b')));
    eq(again.reason, 'NothingToClaim', 'second claim');
});

await test('a winning voter can claim once', async (c) => {
    await settled(c);
    await c.must(c.accounts[5], encode('claim(bytes32)', hash('b')));
    const again = await c.call(c.accounts[5], encode('claim(bytes32)', hash('b')));
    eq(again.reason, 'NothingToClaim', 'second claim');
});

await test('a losing voter gets nothing', async (c) => {
    // Nine up to one down is exactly 90%, which clears the bar. Three to one
    // is 75% and would be REJECTED — the threshold is not a simple majority.
    await settled(c, { upVotes: 9, downVotes: 1 });
    const loser = await c.call(c.accounts[30], encode('claim(bytes32)', hash('b')));
    eq(loser.reason, 'NothingToClaim', 'the down-voter on an accepted submission');
});

await test('a three-to-one majority is rejected, because the bar is 90% not 50%', async (c) => {
    // The bug this replaced: the port had the threshold at 5000, so this
    // passed as accepted. The original sets 9000 in init and bounds
    // setparams to 5000..9500.
    await settled(c, { upVotes: 3, downVotes: 1 });
    const author = await c.call(c.accounts[0], encode('claim(bytes32)', hash('b')));
    eq(author.reason, 'NothingToClaim', 'author claim at 75% approval');
    // And the down-voter, who was right, can claim.
    await c.must(c.accounts[30], encode('claim(bytes32)', hash('b')));
});

await test('nothing can be claimed before finalize', async (c) => {
    await put(c, c.accounts[0], 'a');
    await put(c, c.accounts[0], 'b');
    const r = await c.call(c.accounts[0], encode('claim(bytes32)', hash('b')));
    eq(r.reason, 'WindowOpen', 'revert');
});

await test('a submission under quorum can never be finalized, however long it waits',
    async (c) => {
        // The rule that closes the dead end. The old backstop shut the window
        // seven days past the deadline whatever the turnout, so a submission
        // nobody judged finalized as rejected and its escrow went to
        // down-voters (none) and stakers (possibly none) — minted tokens no
        // action could move.
        await put(c, c.accounts[0], 'a');
        await put(c, c.accounts[0], 'b');
        await vote(c, c.accounts[5], 'b', 1);
        const muchLater = BigInt(365 * 24 * 60 * 60);
        const r = await c.call(c.accounts[0], encode('finalize(bytes32)', hash('b')), { at: muchLater });
        eq(r.reason, 'WindowOpen', 'finalize a year on with one vote');
    });

await test('and a submission nobody voted on has no deadline at all', async (c) => {
    await put(c, c.accounts[0], 'a');
    await put(c, c.accounts[0], 'b');
    const r = await c.must(c.accounts[0], encode('anchors(bytes32)', hash('b')));
    const words = [];
    for (let i = 0; i < r.returned.length; i += 32) words.push(BigInt(bytesToHex(r.returned.slice(i, i + 32))));
    eq(words[3], 0n, 'expiresAt before anyone votes');
});

await test('the clock starts at the first vote, not at submission', async (c) => {
    await put(c, c.accounts[0], 'a');
    await put(c, c.accounts[0], 'b');
    // A month passes with nobody looking, then somebody does.
    const month = BigInt(30 * 24 * 60 * 60);
    await vote(c, c.accounts[5], 'b', 1, { at: month });
    const r = await c.must(c.accounts[0], encode('anchors(bytes32)', hash('b')));
    const words = [];
    for (let i = 0; i < r.returned.length; i += 32) words.push(BigInt(bytesToHex(r.returned.slice(i, i + 32))));
    eq(words[3], month + BigInt(WINDOW), 'expiresAt measured from the first vote');
});

await test('a late first vote still gets a full window', async (c) => {
    // Under the old rule this submission was long past its deadline and the
    // backstop had already shut it. Here the window has only just opened.
    await put(c, c.accounts[0], 'a');
    await put(c, c.accounts[0], 'b');
    const month = BigInt(30 * 24 * 60 * 60);
    await vote(c, c.accounts[5], 'b', 1, { at: month });
    const stillOpen = await vote(c, c.accounts[6], 'b', 1, { at: month + 1n });
    if (!stillOpen.ok) throw new Error(`second vote refused: ${stillOpen.reason}`);
});

await test('reaching quorum does not shut the window early', async (c) => {
    // Both conditions, not either. Quorum inside the window keeps it open.
    await put(c, c.accounts[0], 'a');
    await put(c, c.accounts[0], 'b');
    for (let i = 5; i < 8; i++) await vote(c, c.accounts[i], 'b', 1);
    const fourth = await vote(c, c.accounts[8], 'b', 1);
    if (!fourth.ok) throw new Error(`refused at quorum but inside the window: ${fourth.reason}`);
    const early = await c.call(c.accounts[0], encode('finalize(bytes32)', hash('b')));
    eq(early.reason, 'WindowOpen', 'finalize at quorum but inside the window');
});

await test('it shuts once the window has run AND quorum is met', async (c) => {
    await settled(c);  // three up-votes, finalized past the window
    const late = await vote(c, c.accounts[9], 'b', 1, { at: AFTER });
    eq(late.reason, 'AlreadyFinalized', 'voting after settlement');
});

await test('escrow is held, not dead-ended, while a submission waits', async (c) => {
    // The point of the whole change: the tokens stay claimable by whoever
    // eventually earns them, rather than being divided among nobody.
    await put(c, c.accounts[0], 'a');
    await put(c, c.accounts[0], 'b');
    const held = await escrowOf(c, 'b');
    if (held === 0n) throw new Error('nothing escrowed to hold');
    const year = BigInt(365 * 24 * 60 * 60);
    eq(await escrowOf(c, 'b'), held, 'escrow a year later with no votes');
    // And it is still payable once people turn up.
    for (let i = 5; i < 8; i++) await vote(c, c.accounts[i], 'b', 1, { at: year });
    await c.must(c.accounts[0], encode('finalize(bytes32)', hash('b')), { at: year + BigInt(WINDOW) + 60n });
    await c.must(c.accounts[0], encode('claim(bytes32)', hash('b')), { at: year + BigInt(WINDOW) + 60n });
});

await test('a first-time staker does not inherit rewards paid before they arrived',
    async (c) => {
        // _settleStaker leaves without checkpointing an account with no
        // stake, so `stake` has to set it. Without that a newcomer starts
        // from zero and claims the whole accumulator.
        await put(c, c.accounts[0], 'a');
        await put(c, c.accounts[0], 'b');
        await c.must(c.accounts[9], encode('stake(bytes32,uint256)', hash('n1'), 1000));
        for (let i = 0; i < 3; i++) await vote(c, c.accounts[30 + i], 'b', -1);
        await c.must(c.accounts[0], encode('finalize(bytes32)', hash('b')), { at: AFTER });

        // Everything above accrued to accounts[9]. accounts[10] arrives now.
        await c.must(c.accounts[10], encode('stake(bytes32,uint256)', hash('n1'), 1000), { at: AFTER });
        const latecomer = await c.call(c.accounts[10], encode('claim(bytes32)', hash('b')), { at: AFTER });
        eq(latecomer.reason, 'NothingToClaim', 'a staker who arrived after the reward');
    });

console.log('\nescrow with no recipient');

await test('a rejected submission with no stakers banks the stakers\u2019 half', async (c) => {
    // The leak this closes. distribute_to_stakers returned early when
    // nothing was staked, and half a rejected submission's escrow stayed in
    // the contract with nothing recording that it had.
    await put(c, c.accounts[0], 'a');
    await put(c, c.accounts[0], 'b');
    const escrow = await escrowOf(c, 'b');
    for (let i = 0; i < 3; i++) await vote(c, c.accounts[30 + i], 'b', -1);
    await c.must(c.accounts[0], encode('finalize(bytes32)', hash('b')), { at: AFTER });

    const banked = await c.read('treasury()');
    const stakersHalf = escrow - (escrow * 5000n) / 10000n;
    if (banked < stakersHalf) {
        throw new Error(`treasury ${banked} is less than the stakers' unclaimed ${stakersHalf}`);
    }
});

await test('and when somebody IS staked, they get it instead', async (c) => {
    await put(c, c.accounts[0], 'a');
    await put(c, c.accounts[0], 'b');
    await c.must(c.accounts[9], encode('stake(bytes32,uint256)', hash('n1'), 1000));
    for (let i = 0; i < 3; i++) await vote(c, c.accounts[30 + i], 'b', -1);
    await c.must(c.accounts[0], encode('finalize(bytes32)', hash('b')), { at: AFTER });

    const escrow = await escrowOf(c, 'b');
    const banked = await c.read('treasury()');
    // Only rounding dust should be banked, not the stakers' half.
    if (banked >= escrow / 4n) {
        throw new Error(`treasury ${banked} looks like the stakers' share, not dust`);
    }
    await c.must(c.accounts[9], encode('claim(bytes32)', hash('b')), { at: AFTER });
});

await test('the banked total is spendable, and only that much', async (c) => {
    await put(c, c.accounts[0], 'a');
    await put(c, c.accounts[0], 'b');
    for (let i = 0; i < 3; i++) await vote(c, c.accounts[30 + i], 'b', -1);
    await c.must(c.accounts[0], encode('finalize(bytes32)', hash('b')), { at: AFTER });

    const banked = await c.read('treasury()');
    if (banked === 0n) throw new Error('nothing banked to spend');
    // One more than it holds is refused: the guard that stops this reaching
    // escrow owed to submissions that have not finalized.
    const tooMuch = await c.call(c.accounts[0], encode('spendTreasury(uint256)', banked + 1n));
    if (tooMuch.ok) throw new Error('spent more than was banked');
    await c.must(c.accounts[0], encode('spendTreasury(uint256)', banked));
    eq(await c.read('treasury()'), 0n, 'treasury after spending it');
});

await test('nothing but dust is banked when every share has a recipient', async (c) => {
    await settled(c, { upVotes: 3 });
    const escrow = await escrowOf(c, 'b');
    const banked = await c.read('treasury()');
    if (banked > escrow / 100n) {
        throw new Error(`treasury ${banked} is more than dust against escrow ${escrow}`);
    }
});

console.log(`\n${passed} passed, ${failures.length} failed\n`);
process.exit(failures.length === 0 ? 0 : 1);
