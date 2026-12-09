/**
 * Gas measurement for the EVM port.
 *
 * What it reports per call:
 *   execution  — gas burned by the EVM
 *   intrinsic  — 21,000 plus calldata, which a bare executionGasUsed omits
 *   calldata   — raw bytes, the input to an L2's L1 data-availability cost
 *
 * It does NOT report a dollar figure. On an OP Stack chain the L1 data cost
 * depends on the compressed size and the live blob base fee, and inventing
 * either would produce a confident wrong answer. See docs/19 §5.
 */
import { deploy, encode, hash, ZERO } from './harness.mjs';

const c = await deploy();
const AUTHOR = c.accounts[0];

// Read from the contract rather than restated here. The first version of this
// file kept its own copy of the window and the two drifted the moment the
// rule changed, which cost a debugging round.
const WINDOW = Number(await c.read('voteWindow()'));
const AFTER = BigInt(WINDOW + 60);

const RELEASE = 21; // CREATE_RELEASE_BUNDLE
const LIKE = 41;

const rows = [];
const record = (name, m, note = '') => rows.push({ name, ...m, note });
const put = (who, seed, kind = RELEASE) =>
    c.must(who, encode('put(bytes32,uint8,bytes32)', hash(seed), kind, ZERO));
const vote = (who, seed, val, opts) =>
    c.must(who, encode('vote(bytes32,int8)', hash(seed), val), opts);

// A release submission: the write every contributor makes.
record('put (release, first)', await put(AUTHOR, 'r1'));

// The same at depth, so the emission branch is warm and x/carry are dirty.
for (let i = 2; i <= 20; i++) await put(AUTHOR, 'r' + i);
record('put (release, warm)', await put(AUTHOR, 'r21'));

// A non-content type. The original stopped giving these rows; so does this.
record('put (like — no row)', await put(AUTHOR, 'L1', LIKE), 'what a row would have cost');

record('setRespect', await c.must(AUTHOR,
    encode('setRespect(address,uint64)', '0x' + Buffer.from(c.accounts[1].bytes).toString('hex'), 50)));

// Voting. The first vote on an anchor is a cold slot and also opens the
// window; later ones find the tally warm.
const target = hash('r10');
const targetSeed = 'r10';
record('vote (first — opens the window)', await vote(c.accounts[2], targetSeed, 1));
record('vote (second)', await vote(c.accounts[1], targetSeed, 1));
record('vote (change existing)', await vote(c.accounts[2], targetSeed, -1));

for (let i = 3; i < 23; i++) await vote(c.accounts[i], targetSeed, 1);

// A finalize that is not measured, purely to warm the treasury slot. Without
// it the first measured finalize pays a cold SSTORE the second does not, and
// the turnout comparison below reads as a 19,000-gas difference that has
// nothing to do with turnout.
for (let i = 40; i < 43; i++) await vote(c.accounts[i], 'r3', -1);
await c.must(AUTHOR, encode('finalize(bytes32)', hash('r3')), { at: AFTER });

// Past the window. The original walks every voter here and pushes a transfer
// to each; this is O(1), so the figure should not move with turnout — which
// the control below checks rather than asserts.
record('finalize (22 voters)', await c.must(AUTHOR, encode('finalize(bytes32)', target), { at: AFTER }), 'O(1) in turnout');
record('claim (author)', await c.must(AUTHOR, encode('claim(bytes32)', target), { at: AFTER }));
record('claim (voter)', await c.must(c.accounts[1], encode('claim(bytes32)', target), { at: AFTER }));

const small = 'r2';
for (let i = 30; i < 33; i++) await vote(c.accounts[i], small, 1);
record('finalize (3 voters)', await c.must(AUTHOR, encode('finalize(bytes32)', hash(small)), { at: AFTER }), 'compare with the row above');

record('stake (first on node)', await c.must(AUTHOR, encode('stake(bytes32,uint256)', hash('node1'), 1000)));
record('stake (same node again)', await c.must(AUTHOR, encode('stake(bytes32,uint256)', hash('node1'), 1000)));

const pad = (s, n) => String(s).padEnd(n);
const num = (s, n) => String(s).padStart(n);
console.log();
console.log(pad('operation', 30) + num('execution', 10) + num('intrinsic', 10) + num('total', 9) + num('bytes', 7) + '  note');
console.log('-'.repeat(86));
for (const r of rows) {
    console.log(pad(r.name, 30) + num(r.execution, 10) + num(r.intrinsic, 10) + num(r.total, 9) + num(r.bytes, 7) + '  ' + r.note);
}

const p = rows.find((r) => r.name === 'put (release, warm)');
const v = rows.find((r) => r.name === 'vote (first — opens the window)');
const f = rows.find((r) => r.name === 'finalize (22 voters)');
console.log();
console.log('One submission that attracts 20 votes and is finalized:');
console.log(`  ${p.total} + 20x${v.total} + ${f.total} = ${p.total + 20 * v.total + f.total} gas`);
console.log(`  calldata: ${p.bytes + 20 * v.bytes + f.bytes} bytes raw`);
console.log();
console.log('What the submitter themselves pays:');
console.log(`  ${p.total} gas, ${p.bytes} bytes`);
