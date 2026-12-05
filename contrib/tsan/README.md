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
threads, used for log time stamps and the HTTP `Date` header). Also made atomic: the per-peer `fNetworkNode`, `nMinPingUsecTime`, `nPingNonceSent`, `nPingUsecStart` (written by the message thread, read by `getpeerinfo` and the socket thread) and `nWalletUnlockTime`; `nTimeConnected` is now set before a new peer is visible to other threads; the socket thread checks `vSend.empty()` under `cs_vSend`.

Still reported (87 of 132 tests passed under TSan after these fixes; the rest hit one of these):

- `pindexBest`, `nBestHeight`, `hashBestChain` and the chain work globals are written in `SetBestChain` under `cs_main` and read
  without it (`GetWarnings`, `getwalletinfo`, `ProcessMessage`). The fix is to read them under `cs_main` or make the pointer
  atomic; it touches many call sites, so it is not part of this change. It is the biggest group (about a quarter of the reports).
- `CDataStream` of a peer: the socket thread erases from `vSend` (`net.cpp` send path) while another thread reads its size or
  read position; the receive buffer `vRecv` has the same shape (plan 1.4; #249 changes who closes the socket and clears the
  buffer, and has not been run under this job).
- Two lock-order reports that are not inside Berkeley DB.
