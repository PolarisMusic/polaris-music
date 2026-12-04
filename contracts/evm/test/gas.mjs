/**
 * Gas measurement for the EVM port.
 *
 * Runs against an in-memory EVM rather than Foundry or Hardhat, because this
 * container's proxy blocks both of their installers. `forge test --gas-report`
 * is the right tool anywhere the network allows it; this exists so the number
 * can be produced here at all.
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
import { readFileSync } from 'fs';
import { dirname, resolve, join } from 'path';
import { fileURLToPath } from 'url';
import { createVM } from '@ethereumjs/vm';
import { createBlock } from '@ethereumjs/block';
import { Common, Mainnet, Hardfork } from '@ethereumjs/common';
import { Address, Account, hexToBytes, bytesToHex } from '@ethereumjs/util';
import { keccak_256 } from '@noble/hashes/sha3.js';

const root = resolve(dirname(fileURLToPath(import.meta.url)), '..');
const artifact = JSON.parse(readFileSync(join(root, 'out/PolarisRegistry.json'), 'utf8'));

const GAS_LIMIT = 30_000_000n;

// -------------------------------------------------------------- abi helpers

const selector = (sig) => keccak_256(new TextEncoder().encode(sig)).slice(0, 4);

/** @param {bigint|number|string} v - Encoded as one 32-byte big-endian word. */
function word(v) {
    const out = new Uint8Array(32);
    if (typeof v === 'string') {
        const bytes = hexToBytes(v.startsWith('0x') ? v : `0x${v}`);
        out.set(bytes, 32 - bytes.length);
        return out;
    }
    let n = BigInt(v);
    if (n < 0n) n += 1n << 256n; // two's complement, for int8
    for (let i = 31; i >= 0 && n > 0n; i--) {
        out[i] = Number(n & 0xffn);
        n >>= 8n;
    }
    return out;
}

const encode = (sig, ...args) => {
    const parts = [selector(sig), ...args.map(word)];
    const total = parts.reduce((n, p) => n + p.length, 0);
    const out = new Uint8Array(total);
    let at = 0;
    for (const p of parts) { out.set(p, at); at += p.length; }
    return out;
};

/**
 * What the protocol charges before execution begins: 21,000 for the
 * transaction plus 16 gas per non-zero calldata byte and 4 per zero byte.
 * Omitting it understates every call, and understates the ones with large
 * calldata most — which is exactly the comparison being made here.
 */
function intrinsicGas(data) {
    let gas = 21_000;
    for (const b of data) gas += b === 0 ? 4 : 16;
    return gas;
}

// ------------------------------------------------------------------- set-up

const common = new Common({ chain: Mainnet, hardfork: Hardfork.Cancun });
const vm = await createVM({ common });

const addr = (n) => new Address(hexToBytes('0x' + String(n).padStart(40, '0')));
const ACCOUNTS = Array.from({ length: 64 }, (_, i) => addr(i + 1));
for (const a of ACCOUNTS) {
    await vm.stateManager.putAccount(a, new Account(0n, 10n ** 24n));
}
const AUTHOR = ACCOUNTS[0];

const deploy = await vm.evm.runCall({
    caller: AUTHOR, to: undefined, gasLimit: GAS_LIMIT,
    data: hexToBytes(artifact.bytecode),
});
if (deploy.execResult.exceptionError) throw new Error(`deploy: ${deploy.execResult.exceptionError.error}`);
const CONTRACT = deploy.createdAddress;

/**
 * @returns {{execution: number, intrinsic: number, total: number, bytes: number}}
 */
async function call(caller, data, { expectRevert = false, at = null } = {}) {
    // `at` moves the block clock forward. finalize is gated on the voting
    // window having closed, so without it there is nothing to measure.
    const block = at === null ? undefined : createBlock({ header: { timestamp: at, number: 1n } }, { common });
    const res = await vm.evm.runCall({ caller, to: CONTRACT, gasLimit: GAS_LIMIT, data, block });
    const err = res.execResult.exceptionError;
    if (err && !expectRevert) throw new Error(`reverted: ${reason(res)}`);
    if (!err && expectRevert) throw new Error('expected a revert, got success');
    const execution = Number(res.execResult.executionGasUsed);
    const intrinsic = intrinsicGas(data);
    return { execution, intrinsic, total: execution + intrinsic, bytes: data.length };
}

/** Custom errors come back as a 4-byte selector; name it rather than guess. */
const ERRORS = Object.fromEntries(
    ['AlreadyAnchored()', 'UnknownAnchor()', 'AlreadyFinalized()', 'WindowClosed()',
     'WindowOpen()', 'BadVote()', 'NothingToClaim()']
        .map((sig) => [bytesToHex(selector(sig)), sig])
);
function reason(res) {
    const data = res.execResult.returnValue;
    if (!data || data.length < 4) return res.execResult.exceptionError?.error ?? 'unknown';
    return ERRORS[bytesToHex(data.slice(0, 4))] ?? bytesToHex(data.slice(0, 36));
}

const hash = (seed) => bytesToHex(keccak_256(new TextEncoder().encode(String(seed))));
const ZERO = '0x' + '00'.repeat(32);
const WINDOW = 3 * 24 * 60 * 60;
const RELEASE = 21; // CREATE_RELEASE_BUNDLE
const LIKE = 41;

// ----------------------------------------------------------------- scenarios

const rows = [];
const record = (name, m, note = '') => rows.push({ name, ...m, note });

// A release submission: the write every contributor makes.
record('put (release, first)', await call(AUTHOR, encode('put(bytes32,uint8,bytes32,uint32)', hash('r1'), RELEASE, ZERO, WINDOW)));

// The same at depth, so the emission branch is warm and `x`/`carry` are dirty.
for (let i = 2; i <= 20; i++) {
    await call(AUTHOR, encode('put(bytes32,uint8,bytes32,uint32)', hash('r' + i), RELEASE, ZERO, WINDOW));
}
record('put (release, warm)', await call(AUTHOR, encode('put(bytes32,uint8,bytes32,uint32)', hash('r21'), RELEASE, ZERO, WINDOW)));

// A non-content type. The original stopped giving these rows; so does this.
record('put (like — no row)', await call(AUTHOR, encode('put(bytes32,uint8,bytes32,uint32)', hash('L1'), LIKE, ZERO, WINDOW)), 'what a row would have cost');

// Respect, written by the oracle.
record('setRespect', await call(AUTHOR, encode('setRespect(address,uint64)', bytesToHex(ACCOUNTS[1].bytes), 50)));

// Voting. First vote on an anchor is a cold slot; changing one is warm.
// Not r1: x starts at 1 and ln(1) is 0, so the very first submission in the
// registry's life escrows nothing and has no reward to claim.
const target = hash('r10');
record('vote (first, no respect)', await call(ACCOUNTS[2], encode('vote(bytes32,int8)', target, 1)));
record('vote (first, with respect)', await call(ACCOUNTS[1], encode('vote(bytes32,int8)', target, 1)));
record('vote (change existing)', await call(ACCOUNTS[2], encode('vote(bytes32,int8)', target, -1)));

for (let i = 3; i < 23; i++) {
    await call(ACCOUNTS[i], encode('vote(bytes32,int8)', target, 1));
}

// Finalize, past the window. The original walks every voter here and pushes a
// transfer to each; this is O(1), so the figure should not move with turnout.
// Past the window. The original walks every voter here and pushes a transfer
// to each; this is O(1), so the figure should not move with turnout — which
// the second measurement below checks rather than asserts.
const after = BigInt(WINDOW + 60);
record('finalize (22 voters)', await call(AUTHOR, encode('finalize(bytes32)', target), { at: after }), 'O(1) in turnout');

record('claim (author)', await call(AUTHOR, encode('claim(bytes32)', target), { at: after }));
record('claim (voter)', await call(ACCOUNTS[1], encode('claim(bytes32)', target), { at: after }));

// The control for that claim: a second submission with 3 voters instead of
// 22. If finalize really is O(1), these two numbers match.
const small = hash('r2');
for (let i = 30; i < 33; i++) {
    await call(ACCOUNTS[i], encode('vote(bytes32,int8)', small, 1));
}
record('finalize (3 voters)', await call(AUTHOR, encode('finalize(bytes32)', small), { at: after }), 'compare with the row above');

record('stake (first on node)', await call(AUTHOR, encode('stake(bytes32,uint256)', hash('node1'), 1000)));
record('stake (same node again)', await call(AUTHOR, encode('stake(bytes32,uint256)', hash('node1'), 1000)));

// ------------------------------------------------------------------- report

const pad = (s, n) => String(s).padEnd(n);
const num = (s, n) => String(s).padStart(n);
console.log();
console.log(pad('operation', 28) + num('execution', 10) + num('intrinsic', 10) + num('total', 9) + num('bytes', 7) + '  note');
console.log('-'.repeat(84));
for (const r of rows) {
    console.log(pad(r.name, 28) + num(r.execution, 10) + num(r.intrinsic, 10) + num(r.total, 9) + num(r.bytes, 7) + '  ' + r.note);
}

const put = rows.find((r) => r.name === 'put (release, warm)');
const vote = rows.find((r) => r.name === 'vote (first, no respect)');
const fin = rows.find((r) => r.name === 'finalize (22 voters)');

console.log();
console.log('One submission that attracts 20 votes and is finalized:');
const submission = put.total + 20 * vote.total + fin.total;
console.log(`  ${put.total} + 20x${vote.total} + ${fin.total} = ${submission} gas`);
console.log(`  calldata: ${put.bytes + 20 * vote.bytes + fin.bytes} bytes raw`);
console.log();
console.log('Author-paid portion only (the submitter does not pay for others’ votes):');
console.log(`  ${put.total} gas, ${put.bytes} bytes`);
