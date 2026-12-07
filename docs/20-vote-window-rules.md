# When a voting window opens and closes

**Changed:** two rules, in both contracts. Reverses a deliberate earlier
decision; read §3 before deploying.

---

## 1. The rules

1. **The window opens at the first vote, not at submission.** A record that
   waits a month for its first reader still gets a full window once it has
   one. Until somebody votes, `expires_at` is zero and there is no deadline.

2. **The window shuts only when both conditions hold:** the window has run
   *from the first vote*, **and** quorum has been reached. Either alone is not
   enough. There is no backstop.

In both contracts one function decides this and both call sites use it —
`window_shut` in `polaris.music.cpp`, `windowShut` in `PolarisRegistry.sol` —
so `vote` and `finalize` cannot drift apart on what "closed" means.

## 2. What it fixes

A submission nobody voted on used to finalize as **rejected** when the
backstop expired. The rejected path splits escrow between down-voters and
stakers. With no down-voters the whole share came back as remainder, and
`distribute_to_stakers()` returns early when `total_staked` is zero.

So the tokens stayed in the contract with no action able to move them.
Minted, counted in supply, unspendable by anyone — in a registry whose claim
is that it adds up.

Under the new rules that submission is never finalized, so its escrow is
never divided among nobody. It waits, and is still payable the day three
people read it. `escrow is held, not dead-ended, while a submission waits`
in `contracts/evm/test/behaviour.mjs` is that case, a year on.

## 3. What it costs — read this before deploying

The backstop was not an oversight. Its own comment said:

> *"with no quorum there is no path to finalize(), its escrow is locked
> permanently, and reclaim() can never free its rows because reclaim()
> requires finalization. **This is the escape.**"*

It was added to prevent precisely what this change reintroduces. One leak has
been traded for another, knowingly:

| | Before | After |
|---|---|---|
| Escrow on an unjudged submission | dead-ended: divided among nobody | locked, but still payable later |
| Its 896 bytes of rows | reclaimable after the backstop | **pinned for good** |

The second is the one to watch. `reclaim()` requires finalization, so rows on
a submission that never reaches quorum can never be freed. `ram_policy`'s
ceiling is described in the contract as *"the only thing standing between this
and an unbounded bill"*, and this change stops that budget recycling.

**When the ceiling fills, newcomers are refused sponsorship** — and
"usable without users paying" is the thing this project least wants to break.
Watch `rows_outstanding`.

### A second leak this does not fix

A submission that *is* rejected, with down-voters but no stakers, still
strands `rejected_stakers_pct` — half, by default — in the contract.
`distribute_to_stakers()` returns early and the tokens stop there. The new
rules do not touch this path.

## 4. The change that would end both

Make the rejected path not dead-end: escrow with no recipient goes somewhere
with a path out — burnt, which reduces supply honestly, or to a treasury
governance can spend. Then:

- the rejected-with-no-recipients leak closes, including the §3.1 one the new
  rules leave open;
- the backstop becomes safe to restore, which un-pins the RAM;
- and submissions still cannot be rejected on a technicality, because the
  backstop only ever fires long after the window.

That is the version worth having. These rules are the half of it that can be
done without deciding where unclaimed emission should go — which is a policy
question, not a code one.

## 5. State of the two implementations

**`contracts/evm/src/PolarisRegistry.sol`** — implemented and tested. 27
behavioural tests, and the three mutations that matter were each caught by the
test naming that rule: clock starting at submission, shutting on time alone,
shutting on quorum alone.

**`contracts/polaris.music.cpp`** — implemented, **not compiled**. No CDT in
the environment this was written in, so it has not been through a compiler,
let alone a test. Before trusting it:

```bash
cd contracts && ./build.sh            # needs cdt
cd test && npm test                   # needs a local testnet at 127.0.0.1:8888
```

Specific things a compiler will check and a reader should too: `window_shut`
takes `const anchor&` and `const vote_tally&`, which are declared later in the
class — legal, since member function bodies compile as if after the class is
complete, but worth confirming. And `vote` modifies through a secondary-index
iterator with `same_payer`; `expires_at` is fixed-width and not an index key,
so the row neither grows nor moves, but that is reasoning rather than a test.

## 6. Migration

`expires_at` changes meaning: it was "when voting closes", it is now "when
voting closes, or zero if nobody has voted". Anchors already on jungle4 carry
a non-zero deadline set at submission, so they keep the old behaviour for the
time half and gain the quorum requirement — they can no longer be finalized
below quorum, and any that were relying on the backstop will now wait.

Those are testnet rows and will be resubmitted, so no migration action is
proposed. On a chain where they mattered, they would need one.
