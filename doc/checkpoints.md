# Checkpoints

`src/checkpoints.cpp` lists mainnet blocks the node requires by hash. There are currently three: the genesis block, 80,000 and 90,000.

What a checkpoint does:

- **Lock-in.** A block at a checkpoint's height must have that hash.
- **No forks from before it** (from v4.17). Once the node has the last checkpoint, it refuses any new block below that height: such a block can only be on a fork from before the checkpoint, which can never become the best chain. Without this, forks from the first ~36,000 blocks (difficulty at the minimum, about 1 MH a block) could be mined in bulk and would fill the block files (#253).
- **Faster first sync.** Below the last checkpoint, signatures are not checked while the node catches up. The chain still has to lead to the checkpoint's hash, which commits to every transaction below it.
- **Initial download.** A node counts as catching up until it is past the last checkpoint.

## Adding one

1. Take the hash from at least one node that is fully synced and on the main chain, and check it against a second source (another node or the explorer).
2. Pick a block well behind the tip: a day or more of blocks. A wrong checkpoint splits every node that ships it off the chain.
3. Add it to `mapCheckpoints` and note the date and the source in the commit message.

## Tests

Regtest has no checkpoints. `-regtestcheckpoint=<height>:<hash>` (regtest only) makes a block the last checkpoint for the fork rule, so that `feature_checkpoint_fork.py` can test it. It is not a lock-in and does not change the initial download or signature checks.
