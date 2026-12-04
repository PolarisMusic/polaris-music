# Gas spike — scope

**Purpose:** produce the one number that decides whether the registry moves to
an L2. Nothing else.
**Time box:** one week. Stop when the numbers exist, whatever they say.
**Prerequisite:** none. The Stylus question is settled (see
`18-l2-migration-scoping.md` §5) — the port language is Solidity, target Base.

---

## 1. Two corrections before anything is measured

### "Vaulta writes are free" is false

The contract says otherwise in its own comments. `ram_policy`:

> *Measured 2026-10-14 against Jungle4: one release submission costs 896 bytes
> across its two rows — the anchor and its zeroed tally — which is about 448 a
> row.*

and, on the global ceiling:

> *the only thing standing between this and an unbounded bill.*

There is a whole subsystem — `ram_policy`, `ram_credit`, `self_paid`,
`setrampolicy`, `reclaim` — that exists because Antelope RAM is bought at a
market price and somebody pays for it. Today that somebody is the contract,
sponsoring newcomers up to a ceiling.

So the comparison is not free-versus-metered. **It is RAM at market price
versus gas at market price**, and which is cheaper is an open question rather
than an assumption. Measure both.

### "Cost as a fraction of the reward" is circular

The reward is denominated in a token with no price, and the token has no
price partly because of the problems this migration is meant to address.
Dividing dollars by an unpriced token answers nothing.

Invert it. The costs are knowable in dollars; the reward is knowable in token
units. What the spike should produce is the **break-even token price**: the
price at which one submission's reward covers the cost of making it.

---

## 2. The three numbers

For a realistic submission — one release, 12 tracks, ~30 credits, and the
votes it attracts:

| | Produce |
|---|---|
| **A** | Cost per submission on Base, in USD, at current mainnet fee levels |
| **B** | Cost per submission on Vaulta, in USD, at current A and RAM prices |
| **C** | Break-even token price at registry sizes x = 10³, 10⁴, 10⁵ |

**C** is the deliverable. A and B are inputs to it.

### The reward side of C, from the contract

Emission is `g(x) = m · ln(x) / x` where `m = multiplier_release = 100,000,000`
and `x` is the count of content submissions so far. The author takes
`approved_author_pct = 5000` basis points — half:

```
author_reward_raw(x) = 0.5 · 100_000_000 · ln(x) / x
tokens(x)            = author_reward_raw(x) / 10^precision
break_even_price(x)  = cost_usd / tokens(x)
```

At precision 4, which is what to assume until the mainnet symbol is fixed:

| x | ln(x)/x | author tokens |
|---|---|---|
| 1,000 | 0.006908 | 34.5 |
| 10,000 | 0.000921 | 4.61 |
| 100,000 | 0.000115 | 0.58 |

Check this arithmetic against your own expectation of the curve before
trusting the spike's output — if the token amounts look wrong here, the
multiplier or the precision assumption is wrong, and every downstream number
inherits it.

---

## 3. What to build

Four actions. Not the other twenty-two.

| Action | Why it is in scope |
|---|---|
| `put` (anchor) | The write every submission makes |
| `vote` | The per-actor write that scales with users, not data |
| `finalize` | Touches escrow and the reward split; the loop over voters is the gas risk |
| `stake` | Touches `node_aggregate`; the lottery's economics depend on it |

Skip entirely: the whole RAM subsystem (no equivalent on an L2), every
`set*` admin action, `attest`, `migstake`, `clear`, and `like` — see §4.

No frontend. No indexer. No Neo4j. A Foundry project and a test harness.

---

## 4. Two variants, measured side by side

The spread between these is the actual finding, and skipping the second
produces a number that is wrong in the expensive direction.

**Variant N — naive port.** Fields as the Antelope tables declare them.
`event_cid` as a string, `tags` as a dynamic array, one `vote` transaction per
voter, likes on-chain. 896 bytes of Antelope row is roughly 28 EVM slots; at
20,000 gas for a cold zero-to-nonzero `SSTORE` that is around 560,000 gas of
storage alone, before calldata.

**Variant P — packed.** Four changes, each independently measurable:

1. **Drop `event_cid`.** A CIDv1 with sha2-256 is a fixed prefix plus the
   digest that is already in `hash`. Reconstruct it off-chain. Saves 2–3 slots.
2. **Move `tags` into the event body.** It is searchable metadata; the graph
   already indexes it.
3. **Pack the scalars.** `type` (uint8), `ts` (uint32), `expires_at` (uint32),
   `finalized` (bool), `escrowed_amount` and `submission_x` fit in one slot
   together with room spare.
4. **Batch votes.** EIP-712 signed votes, submitted in bulk by anyone. Measure
   at 1, 10 and 50 votes per transaction.

And one deletion that is not an optimisation but a correction: **likes leave
the chain.** The contract's own comment is that liking *"mints nothing and
gates nothing: no contract action ever read"* it. On a metered chain, the
highest-volume write in the system is provenance for a feature nothing
depends on. Measure it once for the record, then exclude it from A.

---

## 5. Methodology — the trap

On an OP Stack chain the fee has two parts, and a spike that measures only
`receipt.gasUsed` will understate the real cost badly:

- **L2 execution gas** — cheap, and what every Foundry gas report shows.
- **L1 data availability** — the compressed calldata posted to Ethereum,
  billed via the blob base fee. Frequently the larger half.

Both must be captured. On Base the receipt carries OP Stack extensions
(`l1Fee`, `l1GasUsed`); read them, do not infer them.

**Base Sepolia's L1 fee is priced off Sepolia, which is not representative of
mainnet.** Do not quote a testnet total as the answer. Either:

- measure `gasUsed` and compressed calldata bytes on Sepolia, then price them
  with current Base mainnet L2 gas price and Ethereum mainnet blob base fee;
  or
- fork Base mainnet with Anvil `--fork-url` and measure against live fee
  parameters.

Do both if they disagree, and report the disagreement rather than averaging it.

Report a **range**, not a point: fees move. Quote at the 10th, 50th and 90th
percentile of blob base fee over the preceding 30 days, and say which is used
in C.

### The Vaulta baseline (B)

- 896 bytes per submission, already measured against Jungle4.
- Price it at the current RAM market rate in A, and A in USD.
- Establish whether the anchor row is ever reclaimed. `reclaim` erases vote
  rows after `finalize`; the anchor appears to be permanent. **If it is
  permanent, RAM is a cost; if it is returned, it is a deposit** — and that
  single fact can swing B by an order of magnitude.

---

## 6. Decision rule, fixed in advance

Write the rule down before seeing the numbers.

- **Break-even price at x = 10⁴ is below $0.01** → gas is not a factor. Migrate
  on the ecosystem arguments, which already point that way.
- **Between $0.01 and $0.10** → migrate, but batching votes and dropping likes
  become mandatory rather than optional, and the emission curve needs
  revisiting.
- **Above $0.10** → stop. Either Antelope's cost model is genuinely buying
  something, or the emission curve cannot support paid contribution on any
  metered chain. Both deserve an answer before more code is written.

---

## 7. What this will probably show, recorded so it can be wrong

Rough prior, to be falsified: at a plausible $0.01–0.05 per submission on
Base, break-even lands near $0.0005 at x = 10³ and near $0.03 at x = 10⁵.

If that holds, the finding is **not** that one chain is cheaper. It is that
gas does not decide the chain question at all — and that the emission curve
has a horizon where contributing stops paying for itself regardless of chain,
because `ln(x)/x` decays faster than any plausible token appreciation.

That would be a result about the token model, not the infrastructure, and a
more important one.

---

## 8. Non-goals

- Porting the other 22 actions.
- The lottery's randomness redesign. Known to be needed (L2 block hashes are
  sequencer-influenced); not part of this measurement.
- Any frontend, wallet or indexer work.
- Optimising past Variant P. If P is not cheap enough, the answer is a design
  change, not more assembly.
