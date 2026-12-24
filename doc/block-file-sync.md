# When the block files are synced

A block is written to `blk0001.dat` (and the next files), and its entry goes into the block index (`blkindex.dat`, Berkeley DB with
`DB_TXN_WRITE_NOSYNC`, so a committed change can reach the disk at any time). After a power cut the index must never name a
*connected* block that is not on the disk: going back past a damaged block means disconnecting it, and that reads its transactions;
the only way out otherwise is `-reindex`.

## After the initial download

Every block is synced to disk before its index entry is written, and connected at once.

## During the initial download

Blocks taken in from a peer (or `-loadblock`, `-reindex`) while the node counts as downloading (`IsInitialBlockDownload()`) may wait:

1. The block is written and flushed, but not fsynced. Its index entry is written, but the block is **not connected**.
2. When `-blocksyncbatch` blocks (default 500) have gathered, or `-blocksyncseconds` (default 5) have passed since the first, or the
   node ends the download, or it stops: the block files are fsynced, **then** the blocks are connected (the path of a
   reorganisation to a longer branch). When the block file changes, the file that is full is fsynced.

`-blocksyncbatch=1` syncs and connects every block, as before. The chain, `getblockcount` and `getbestblockhash` lag by up to one
batch while the download runs. Only the next block of the chain waits: a block on a side branch, or one mined or submitted locally,
is synced at once, and so is everything that is waiting when one arrives.

## At the start

A block that is only indexed may be lost with nothing worse than fetching it again. The start looks at the index entries above the
best chain: one whose block does not read back and pass `CheckBlock` is erased, with the entries built on it, and the block is
fetched again (`LoadBlockIndex(): N block(s) above the best chain did not reach the disk and were forgotten`). Entries whose blocks
read back are kept and connected, once their files are synced, with the next batch (`N block(s) above the best chain were kept`).

## Tests

`test/functional/feature_deferred_block_sync.py`: batching; `kill -9` with blocks waiting; the block file cut back to its last
synced size (a lost write); the file cut in the middle of the waiting blocks; headers-first; a block of a batch that fails to connect. `feature_blockfile_sync.py`: locally
produced blocks are synced one by one.
