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

`reclaim()` requires finalization, so rows on a submission that never reaches
quorum cannot be freed *until it reaches quorum*. That is a backlog, not a
trap: anyone wanting the rows back votes on the submission, and once three
voters and the window have passed it resolves either way and `reclaim()`
works. Curation clearing its own queue is the system working.

The residual risk is narrower, and it is asymmetric cost. Creating a
submission is sponsored; clearing an unwanted one takes three people and a
window. An adversary can therefore pin rows faster than curators free them.
Two things bound it: `rows_per_account` caps how much any one account can
hold open (30 rows by default, about ten submissions in flight), so the
attack needs many accounts, and Antelope accounts are not free to create.

So: worth watching `rows_outstanding`, not worth redesigning around. An
earlier draft of this file called it an unbounded bill. That was wrong.

### A second leak this does not fix

A submission that *is* rejected, with down-voters but no stakers, still
strands `rejected_stakers_pct` — half, by default — in the contract.
`distribute_to_stakers()` returns early and the tokens stop there. The new
rules do not touch this path.

## 4. Escrow with no recipient — done

Implemented. Escrow that is distributed to nobody is credited to the contract
account, which is where it already sat: `put()` mints escrow to `get_self()`,
so nothing is transferred. What changed is that it is now *counted*.

That distinction is the whole fix. The tokens were never lost. They were
indistinguishable from active escrow and from `pending_reward` obligations,
so the contract's balance could not be decomposed and nobody could say
whether it added up — in a registry whose claim is that it does.

**`g.treasury`** holds the running total, and **`spendtreas(to, quantity,
memo)`** is the way out, bounded by that counter so it can never reach escrow
owed to submissions still open. Without the action the counter would be an
audit of a dead end rather than a fix for one.

Three paths credit it, all inside `distribute_to_stakers`, which now reports
what it could not place instead of returning in silence:

| path | before |
|---|---|
| nothing staked at all | whole share dropped |
| a node whose share rounds to zero | that node's dust dropped |
| a staker share below `MIN_PENDING_REWARD` | dropped rather than open a row |

The first is the one that mattered: `rejected_stakers_pct` is 5000, so half
of every rejected submission's escrow vanished from the accounts whenever
nobody was staked.

The approved path needed nothing — its voter remainder already falls through
to the author.

### The backstop stays removed

Restoring it is now *safe* — a submission nobody judged would reject, and its
escrow would land in the treasury rather than nowhere. It has not been
restored, because §3 established that the RAM it would recover is a backlog
rather than a leak, and reinstating it would undo the rule change in §1 for a
problem that turned out not to be one. Revisit if `rows_outstanding` says
otherwise.

## 4a. Two port bugs this surfaced

Asking whether quorum required an upvote turned out to be the wrong question —
it does not; quorum counts `up_voter_count + down_voter_count`, so three
down-votes satisfy it and reject. But checking produced two genuine defects in
the Solidity port, which had claimed to be faithful and was not:

| | `polaris.music.cpp` | port, before |
|---|---|---|
| `approval_threshold_bp` | **9000** — a 90% bar, set in `init`, `setparams` bounded to 5000..9500 | 5000 |
| `max_vote_weight` | **100** | 1000 |

The threshold is the serious one: at 5000 a three-to-one majority passed, and
at 9000 it is rejected, because the bar is not a simple majority. A test
asserting that now exists, and the old value fails it.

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
