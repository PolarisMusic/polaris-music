/**
 * Compile with the solc npm package.
 *
 * Not Foundry and not Hardhat: this container's egress proxy blocks
 * foundry.paradigm.xyz and binaries.soliditylang.org, so neither can install
 * or fetch a compiler. The solc npm package carries the compiler inline and
 * works offline, which is the whole reason for this script existing. Use
 * `forge` instead wherever the network allows it.
 */
import { readFileSync, writeFileSync, mkdirSync } from 'fs';
import { dirname, resolve, join } from 'path';
import { fileURLToPath } from 'url';
import solc from 'solc';

const here = dirname(fileURLToPath(import.meta.url));
const root = resolve(here, '..');

/** Resolve `solady/...` and relative imports off node_modules and src. */
function findImport(path) {
    for (const base of [join(root, 'node_modules'), join(root, 'src'), root]) {
        try {
            return { contents: readFileSync(join(base, path), 'utf8') };
        } catch { /* try the next root */ }
    }
    // solady publishes its sources under src/
    try {
        return { contents: readFileSync(join(root, 'node_modules', path.replace(/^solady\//, 'solady/src/')), 'utf8') };
    } catch (error) {
        return { error: `not found: ${path}` };
    }
}

const input = {
    language: 'Solidity',
    sources: {
        'PolarisRegistry.sol': { content: readFileSync(join(root, 'src/PolarisRegistry.sol'), 'utf8') },
    },
    settings: {
        // Matches what a production deployment would use. Measuring unoptimized
        // bytecode would overstate every number in the report.
        optimizer: { enabled: true, runs: 200 },
        // The legacy pipeline runs out of stack on `put`'s packed struct
        // writes. viaIR is what a production deploy would use regardless.
        viaIR: true,
        evmVersion: 'cancun',
        outputSelection: { '*': { '*': ['abi', 'evm.bytecode.object', 'evm.deployedBytecode.object'] } },
    },
};

const out = JSON.parse(solc.compile(JSON.stringify(input), { import: findImport }));

const fatal = (out.errors ?? []).filter((e) => e.severity === 'error');
// Dependency warnings drown everything else: solady trips a deprecated-natspec
// warning 70-odd times and none of it is actionable here.
const ours = (e) => !(e.sourceLocation?.file ?? '').startsWith('solady/');
for (const e of (out.errors ?? []).filter((e) => e.severity === 'error' || ours(e))) {
    console.log(e.formattedMessage.trim());
}
const hidden = (out.errors ?? []).length - (out.errors ?? []).filter((e) => e.severity === 'error' || ours(e)).length;
if (hidden > 0) console.log(`(${hidden} dependency warning(s) suppressed)`);
if (fatal.length) {
    console.error(`\n${fatal.length} error(s); nothing written.`);
    process.exit(1);
}

const artifact = out.contracts['PolarisRegistry.sol'].PolarisRegistry;
mkdirSync(join(root, 'out'), { recursive: true });
writeFileSync(join(root, 'out/PolarisRegistry.json'), JSON.stringify({
    abi: artifact.abi,
    bytecode: '0x' + artifact.evm.bytecode.object,
    deployedBytecode: '0x' + artifact.evm.deployedBytecode.object,
}, null, 2));

const size = artifact.evm.deployedBytecode.object.length / 2;
console.log(`compiled with solc ${solc.version()}`);
console.log(`deployed size: ${size} bytes (limit 24576)`);
