/**
 * Shared EVM harness: deploy the contract into an in-memory VM, encode calls,
 * run them, and report gas.
 *
 * Not Foundry and not Hardhat — this container's proxy blocks both installers
 * (foundry.paradigm.xyz and binaries.soliditylang.org). `forge test` is the
 * right tool wherever the network allows it.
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
export const GAS_LIMIT = 30_000_000n;

export const selector = (sig) => keccak_256(new TextEncoder().encode(sig)).slice(0, 4);
export const hash = (seed) => bytesToHex(keccak_256(new TextEncoder().encode(String(seed))));
export const ZERO = '0x' + '00'.repeat(32);

/** @param {bigint|number|string} v - One 32-byte big-endian word. */
export function word(v) {
    const out = new Uint8Array(32);
    if (typeof v === 'string') {
        const bytes = hexToBytes(v.startsWith('0x') ? v : `0x${v}`);
        out.set(bytes, 32 - bytes.length);
        return out;
    }
    let n = BigInt(v);
    if (n < 0n) n += 1n << 256n; // two's complement, for int8
    for (let i = 31; i >= 0 && n > 0n; i--) { out[i] = Number(n & 0xffn); n >>= 8n; }
    return out;
}

export function encode(sig, ...args) {
    const parts = [selector(sig), ...args.map(word)];
    const out = new Uint8Array(parts.reduce((n, p) => n + p.length, 0));
    let at = 0;
    for (const p of parts) { out.set(p, at); at += p.length; }
    return out;
}

/**
 * 21,000 plus 16 gas per non-zero calldata byte and 4 per zero byte. Charged
 * before execution begins, and omitted by a bare executionGasUsed — which
 * understates the calls with the most calldata by the most.
 */
export function intrinsicGas(data) {
    let gas = 21_000;
    for (const b of data) gas += b === 0 ? 4 : 16;
    return gas;
}

const ERRORS = Object.fromEntries(
    ['AlreadyAnchored()', 'UnknownAnchor()', 'AlreadyFinalized()', 'WindowClosed()',
     'WindowOpen()', 'BadVote()', 'NothingToClaim()']
        .map((sig) => [bytesToHex(selector(sig)), sig.replace('()', '')])
);

/** @returns {Promise<Object>} A deployed contract with call helpers bound. */
export async function deploy() {
    const artifact = JSON.parse(readFileSync(join(root, 'out/PolarisRegistry.json'), 'utf8'));
    const common = new Common({ chain: Mainnet, hardfork: Hardfork.Cancun });
    const vm = await createVM({ common });

    const accounts = Array.from({ length: 64 },
        (_, i) => new Address(hexToBytes('0x' + String(i + 1).padStart(40, '0'))));
    for (const a of accounts) await vm.stateManager.putAccount(a, new Account(0n, 10n ** 24n));

    const created = await vm.evm.runCall({
        caller: accounts[0], to: undefined, gasLimit: GAS_LIMIT,
        data: hexToBytes(artifact.bytecode),
    });
    if (created.execResult.exceptionError) {
        throw new Error(`deploy failed: ${created.execResult.exceptionError.error}`);
    }
    const to = created.createdAddress;

    function reason(res) {
        const data = res.execResult.returnValue;
        if (!data || data.length < 4) return res.execResult.exceptionError?.error ?? 'unknown';
        return ERRORS[bytesToHex(data.slice(0, 4))] ?? bytesToHex(data.slice(0, 36));
    }

    /**
     * @param {Address} caller
     * @param {Uint8Array} data
     * @param {{at?: bigint|null}} [options] - `at` moves the block clock, which
     *   is the only way to reach anything gated on the voting window closing.
     */
    async function call(caller, data, { at = null } = {}) {
        const block = at === null ? undefined
            : createBlock({ header: { timestamp: at, number: 1n } }, { common });
        const res = await vm.evm.runCall({ caller, to, gasLimit: GAS_LIMIT, data, block });
        const execution = Number(res.execResult.executionGasUsed);
        const intrinsic = intrinsicGas(data);
        return {
            ok: !res.execResult.exceptionError,
            reason: res.execResult.exceptionError ? reason(res) : null,
            returned: res.execResult.returnValue,
            execution, intrinsic, total: execution + intrinsic, bytes: data.length,
        };
    }

    /** Throws on revert — for the steps a test needs to succeed. */
    async function must(caller, data, options) {
        const r = await call(caller, data, options);
        if (!r.ok) throw new Error(`unexpected revert: ${r.reason}`);
        return r;
    }

    /** @returns {bigint} A uint read back through a public getter. */
    async function read(sig, ...args) {
        const r = await must(accounts[0], encode(sig, ...args));
        return BigInt(bytesToHex(r.returned));
    }

    return { vm, common, accounts, to, call, must, read };
}
