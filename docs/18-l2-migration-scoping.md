# Migrating Polaris to an Ethereum L2 — scoping

**Status:** scoping, nothing decided beyond the boundary. No code written.
**Decision taken:** the whole system moves. Not a split with Vaulta.

---

## 1. Why

Not post-quantum. That question prompted the review, but it does not justify a
move: every major chain is ECC, Ethereum's own post-quantum target is 2029,
and the preprint that raised the alarm (IACR ePrint 2026/3020) is unreviewed
and conditional on an unverified lemma. If ECDLP falls before 2029 both chains
die together.

The reason is ecosystem. Three facts, each an economic judgement by a party
with full visibility:

- Vaulta retired its own EVM, infrastructure support ending 8 October 2025,
  consolidating into exSat.
- Tether sunset native USDT on 1 September 2025 and froze the remainder.
  Stablecoin issuers do not abandon chains that have users.
- Multichain collapsed in 2023 and nothing replaced it. As late as the
  September 2025 block producer meeting, the guidance for stranded funds was
  to run a temporary node.

Every problem the project has hit in this area has the same root:

| Symptom | Cause |
|---|---|
| Paper-thin DEX liquidity | ghost chain |
| No trustless stablecoin to pay contributors in | ghost chain (USDT left) |
| No route to ETH liquidity without a custodian | ghost chain (no bridges) |
| No post-quantum roadmap | ghost chain (no developers to build one) |

On an L2 with native USDC the payout problem dissolves rather than being
solved: contributors can be paid in dollars, with no bridge, no custodian, no
volatility, and nothing to explain to someone who only knows albums.

### Why not the split

The original plan was registry on Vaulta, value on an L2. It was rejected for
two reasons.

The lottery is the only demand mechanism in the system — `lottery_config` says
so directly: staking buys attention at a price that scales with registry size.
If the token is liquid on an L2 but the sink is on Vaulta, every buyer has to
bridge in order to stake. Nobody will. The sink must sit where the liquidity
is, which pulls the token, staking and the lottery onto the L2 — most of the
economic layer, not "value transfer txs".

And a split means two chains, two wallets, two onboarding flows for a
population described as musicians who just know albums. That cost is larger
than the contract rewrite and would have to be engineered around from day one.

---

## 2. What moves

### Replaced

| Component | Size | Notes |
|---|---|---|
| `contracts/polaris.music.cpp` | 2,948 lines | 26 actions, 16 tables. The main work. |
| `substreams/` | ~870 lines Rust | Antelope-specific. Replaced by EVM log indexing. |
| `frontend/src/wallet/WalletManager.js` | 519 lines | WharfKit/SessionKit → an Ethereum wallet stack |
| `frontend/src/contracts/polarisAbi.js` | — | Antelope ABI → Solidity ABI |
| `frontend/src/wallet/WalletPluginPasskey.js`, `passkey.js` | — | Ports *well*: ERC-4337 smart accounts support passkey signers natively |
| ~12 backend files | — | `chainReaderService`, `stakeService`, `lotteryPeriod`, `verifyEventSignature`, `runChainSource`, `ship/*`, `routes/crypto`, `routes/curate`, `ingestion` |

Contract actions to port: `put`, `attest`, `like`, `unlike`, `updrespect`,
`setoracle`, `setcouncil`, `setparams`, `setlottery`, `setrampolicy`,
`setvwindows`, `setmults`, `setdistr`, `pause`, `unpause`, `vote`, `finalize`,
`reclaim`, `stake`, `migstake`, `refundstake`, `unstake`, `claimreward`,
`claimall`, `init`, `reinit`, `clear`.

Several are Antelope-specific and simply disappear: `setrampolicy`,
the `ram_policy` / `ram_credit` / `self_paid` tables exist because Antelope
charges RAM. An L2 has no equivalent, so that whole subsystem is deleted
rather than ported.

### Survives untouched

The majority of the system, and the reason this is viable at all:

- Neo4j schema and all graph operations (`backend/src/graph/`)
- Event storage: IPFS, S3, Redis (`backend/src/storage/`)
- Identity service, provisional ids, fingerprints (`backend/src/identity/`)
- The whole API surface, GraphQL and REST
- Every importer: Discogs, Spotify, Bandcamp, MusicBrainz
- The entire visualization (`frontend/src/visualization/`, ~11k lines)
- Credit classification, `creditKind.js`, roster logic

### Changes shape but not substance

Account identity goes from a human name (`polaristest2@active`) to an address.
This touches `Account` nodes and the `SUBMITTED` edge, and therefore the
provenance chain — credit edge `.claim_id` → `Claim.event_hash` →
`(Account)-[:SUBMITTED {event_hash}]->(Release)` — which is the only thing
separating two releases by the same band. The structure survives; the
identifier format changes. Consider ENS or a display-name mapping so the UI
does not regress to showing hex.

---

## 3. The gas question

This is the risk that decides the project, and the architecture is already
better placed than it looks.

**One event is one on-chain row.** The release bundle lives in IPFS; only the
hash is anchored. A submission with 12 tracks and 30 credits is therefore
*one* write, not 43. The `anchor` row packs into roughly three or four storage
slots — `hash`, `parent`, the author, and the scalars (`type`, `ts`,
`expires_at`, `finalized`, `escrowed_amount`, `submission_x`) which fit in one.

Two cheap wins available while porting:

- `event_cid` need not be stored. A CIDv1 with sha2-256 is a fixed prefix plus
  the digest that is already in `hash`. Reconstruct it off-chain and save
  two or three slots per anchor.
- `tags` is a variable-length vector that belongs in the event body.

**The real cost is per-actor actions, which scale with users, not data:**

| Action | Frequency | Mitigation |
|---|---|---|
| `vote` | once per voter per submission | EIP-712 signed votes aggregated and submitted in batches |
| `like` | unbounded | **Drop from chain entirely.** The contract's own comment: "Liking mints nothing and gates nothing: no contract action ever read" it. On a metered chain, on-chain likes are pure provenance for a feature nothing depends on. Move to graph state. |
| `stake` / `unstake` | per staker | Inherent; stakers are buying something and can pay for it |
| `claimreward` | per earner | Batch into merkle-root claims per epoch |

Removing likes and batching votes takes out the two highest-volume write
classes before a single measurement is taken.

---

## 4. The measurement that decides it

Everything above is reasoning. One number settles the question:

> **Cost per submission, as a fraction of what a submitter earns for it.**

Produce it with a time-boxed spike — port only `put`/anchor, `vote`,
`finalize` and `stake` to a testnet, then measure one realistic submission
(12 tracks, ~30 credits) and the votes it attracts, with and without
merkle-batched anchors and batched votes.

- Under ~10% → migrate. Every other argument already points that way.
- Over ~50% → Antelope's free-at-point-of-use model is buying something real,
  and the answer is to stay and solve payouts another way.

Do not write the other 22 actions before this number exists.

---

## 5. Which L2

Decide this **last**, once the port language and gas profile are known.

| | For | Against |
|---|---|---|
| **Base** | Coinbase-operated; native USDC; the shortest path from "earned" to money in a bank account, which is exactly the secondary goal. Best consumer distribution. | Solidity only |
| **Arbitrum** | Deepest DeFi liquidity; most mature | **Stylus is not an option.** See below. |
| OP Mainnet, others | — | No distinguishing advantage here |

**Decision: Base, in Solidity.** Contributors converting tokens to money is
the goal, and Coinbase's off-ramp is the shortest route there.

### Stylus is closed, and the reason is itself an argument

Stylus supports C and C++, which would have meant porting rather than
rewriting the contract. It is unavailable, and plan for it to stay that way:

- The Arbitrum Security Council **paused new Stylus contract activations on
  2 October 2026**, after AI-assisted attacks on WASM contracts. Existing
  activated contracts still run and are still callable; ArbOS 61 renewed
  every active one on Arbitrum One so none expires before 20 August 2027.
  Solidity deployment was never affected.
- Reopening is a governance process, not a switch. A constitutional AIP would
  create a Stylus Activation Contract letting the Arbitrum Foundation approve
  contracts that pass a limited security audit, with Trail of Bits named as
  auditor. As of early December 2026 it was at the Snapshot stage, not
  on-chain, and the activation terms of use were still unpublished.
- **Even after it reopens, deploying Stylus stops being permissionless.** It
  would mean clearing an audit gate and Foundation approval. For a project
  this size that is a schedule risk with no upper bound.

The cause matters beyond Arbitrum. The pause came from AI-assisted
bug-finding against a newer execution environment — the concrete version of
the AI-and-cryptography worry that started this review, pointing the other
way. The risk that materialised was not broken mathematics; it was
implementation bugs found faster than they could be patched, in the VM with
the shortest adversarial history. That is a reason to prefer the boring,
heavily-attacked EVM over a novel runtime, independent of the pause.

---

## 6. Risks, ranked

1. **Gas per submission exceeds the reward.** Kills the model. Mitigated by
   measuring first (§4). This is why the spike precedes everything.
2. **The rewrite is underestimated.** 2,948 lines of C++ with an emission
   curve, vote tallies, Respect, stake aggregates and a lottery with a
   block-hash seed. The lottery in particular needs rethinking: it draws on a
   future block id for unpredictability, and L2 block hashes are not a safe
   randomness source. Needs a commit-reveal or a VRF.
3. **Two-wallet UX** — eliminated by this decision, and worth recording as the
   reason the split was rejected.
4. **Fractally/Respect integration.** The oracle must write to the L2 instead.
   Unknown whether anything on the Fractally side constrains that.
5. **Token supply continuity.** Testnet, so nothing is owed. Decide
   deliberately whether testnet balances carry over (recommended: no).

---

## 7. Sequence

1. ~~Verify the Stylus activation pause.~~ **Done — paused since 2 October
   2026, reopening unresolved and permissioned when it comes. The port is
   Solidity.**
2. Spike and measure (§4). About a week.
3. Decide go/no-go on the number.
4. Pick the L2.
5. Redesign the lottery's randomness source.
6. Port the remaining actions.
7. Replace the wallet layer; ERC-4337 with passkey signers.
8. Replace Substreams with EVM log indexing.
9. Re-point the Fractally oracle.

Steps 2–3 are the only ones worth doing before the number exists.

---

## 8. Open questions

- Does anything on the Fractally side constrain where Respect is written?
- Does the token stay reward-and-stake in one asset, or split into a liquid
  payout asset (USDC) and a separate governance/staking token? The contract
  currently uses one symbol for both — `init(oracle, token_contract,
  token_symbol)` — and paying contributors in USDC while staking a project
  token would need two.
- Do testnet balances and submissions carry over, or is this a clean start?
