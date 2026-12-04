# EVM port of the Polaris registry

Lives **beside** `../polaris.music.cpp`, not instead of it. The Antelope
contract is what runs today; this is the candidate, kept in the same repo so
the two can be compared on the same event stream rather than on estimates.

Scope is the four actions that carry the system — `put`, `vote`, `finalize`,
`stake` — per `docs/19-gas-spike-scope.md`. The other twenty-two are
deliberately absent until the measurement says the migration is worth doing.

```bash
npm install
npm run build    # compile
npm test         # 20 behavioural tests against the original's semantics
npm run gas      # gas per operation
```

## Why not Foundry or Hardhat

Both. This container's egress proxy blocks `foundry.paradigm.xyz` and
`binaries.soliditylang.org`, so neither can install a compiler. The `solc` npm
package carries one inline and works offline, and the tests run against an
in-memory `@ethereumjs/vm`.

**Use `forge` wherever the network allows it.** `forge test --gas-report` is
the right tool; this harness exists so the numbers could be produced here at
all. Nothing in `src/` depends on it.

## Measured

Cancun, optimizer on (200 runs), `viaIR`. Deployed size 4,689 bytes.
`intrinsic` is the 21,000 plus calldata that a bare `executionGasUsed` omits.

| operation | execution | total | calldata |
|---|---|---|---|
| `put` (release) | 56,341 | **78,349** | 132 B |
| `put` (like — no row written) | 4,626 | 26,634 | 132 B |
| `vote` (first on a submission) | 50,695 | 72,399 | 68 B |
| `vote` (subsequent) | 29,575 | 51,279 | 68 B |
| `vote` (changing one) | 11,539 | 33,615 | 68 B |
| `finalize` | 29,295 | 50,871 | 36 B |
| `claim` (author) | 6,830 | 28,406 | 36 B |
| `claim` (voter) | 4,359 | 25,935 | 36 B |
| `stake` (first on a node) | 46,712 | 68,440 | 68 B |

A submitter pays only for their own `put`: **78,349 gas, 132 bytes.**

No dollar figure is quoted. On an OP Stack chain the L1 data cost depends on
compressed size and the live blob base fee, and inventing either produces a
confident wrong answer. See `docs/19` §5 for how to price these.

### finalize does not scale with turnout

22 voters: 29,295 execution gas. 3 voters: 29,295. Identical, which is the
point of the divergence below and is checked rather than asserted — both rows
are in `npm run gas`.

## Where this departs from the Antelope contract

Two changes, both forced, both commented at the site:

**`finalize` pushed; this pulls.** The original walks the vote index twice and
sends a token transfer to every voter inside the call. Neither half survives
the EVM — a mapping cannot be iterated, and N transfers in one transaction is
unbounded gas that a popular submission would brick. So `finalize` records the
per-voter share in O(1) and voters call `claim`. It divides by the counts the
tally already maintains, so nothing needs enumerating.

A consequence worth knowing: the original zeroes `escrowed_amount` after
paying, and that zero doubles as the "already paid" marker. Pull claims need
the amount to stay readable, so the marker became its own `authorClaimed`
flag. Without it the author could claim their half repeatedly — a bug the gas
harness walked straight past and `npm test` catches.

**An anchor is keyed by its own hash.** The original carries an
auto-incrementing id plus a `byhash` secondary index; a mapping gives that for
free, so both go.

## What is deliberately not here

- The RAM subsystem (`ram_policy`, `ram_credit`, `self_paid`, `setrampolicy`).
  It exists because Antelope sells storage; there is no equivalent to port.
- `like` / `unlike`. The original says liking *"mints nothing and gates
  nothing: no contract action ever read"* it. On a metered chain that is the
  highest-volume write in the system paying for a feature nothing depends on.
  `put` still accepts the type and writes no row — measured above at 26,634
  gas, nearly all of it intrinsic.
- The admin setters, and the lottery.

## Known gap before any deployment

The lottery's randomness. The Antelope draw seeds from a future block id, and
that is the security property: stakes snapshot at the period's first block and
the seed does not exist yet. **L2 block hashes are sequencer-influenced and
cannot carry that.** A commit-reveal or a VRF is needed, and it is a redesign
rather than a port.
