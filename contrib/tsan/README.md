# ThreadSanitizer

`.github/workflows/build.yml` has a `tsan` job: the functional tests against a daemon built with `-fsanitize=thread`. It is
**report only** (`continue-on-error`) until the list below is empty, then it should become a required job. The test framework
fails any test whose node prints a ThreadSanitizer report.

Run it locally (gcc 13 and TSan work; on a kernel with `vm.mmap_rnd_bits=32` the daemon must start without address randomisation,
for example through `setarch x86_64 -R <daemon>`, or set `vm.mmap_rnd_bits=28`):

    cmake .. -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_CXX_FLAGS="-fsanitize=thread -O1 -g" -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread" ...
    TSAN_OPTIONS="suppressions=contrib/tsan/tsan.supp" python3 test/functional/test_runner.py --corgicoind build-tsan/corgicoind -j 3

`tsan.supp` hides lock-order reports that are inside Berkeley DB's own mutexes only.

## What the first runs found (2026-12-05, master plus the fixes in this change)

Fixed here: `nWalletDBUpdated` (plain integer bumped by every wallet write, watched by the flush thread), `vnThreadsRunning`
(read by `StopNode` while the threads count themselves in and out), `fRequestShutdown`, and `gmtime()` (a buffer shared by all
threads, used for log time stamps and the HTTP `Date` header).

Still reported (84 of 132 tests passed under TSan after those fixes; the rest hit one of these):

- `CDataStream` receive buffer of a peer (`vRecv`) touched by the socket thread and the message thread without a common lock
  (plan 1.4; #249 changes who closes the socket and clears the buffer, and has not been run under this job).
- `pindexBest`, `nBestHeight` and the chain work globals written in `SetBestChain` under `cs_main` and read without it
  (for example in `ProcessMessage`, `getwalletinfo`).
- `CNode::nMinPingUsecTime` and neighbouring per-peer counters written by the message thread and read by `getpeerinfo`.
- `ThreadSocketHandler2` reading per-peer fields (`net.cpp:1133`) that the message thread writes.
- One lock-order report that is not inside Berkeley DB.
