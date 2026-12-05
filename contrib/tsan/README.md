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

From the first CI run (artifact `tsan-datadirs`): `mapMultiArgs[...]` inserted a missing option while another thread read the map (now `GetMultiArgs()`, which does not insert); the `nLoops` counter in `IMPLEMENT_RANDOMIZE_STACK` is atomic; `CSemaphoreGrant::fHaveGrant` is atomic (an outbound grant is moved by the connecting thread and released by the socket thread). `~CNode` tells TSan that the per-peer mutexes are gone: a later peer at the same address inherited the old one's lock order and gave reports of inversions that cannot happen.

Still reported (118 of 132 tests passed under TSan with these fixes, 4 skipped; some of the 10 that did not were slowed past their time limits by the instrumentation or were run from a copy of the tree without `contrib` in it, so they are not all real reports):

- `CNode::fDisconnect` is a plain bool set by the message thread (`ProcessGetData`) and read by the socket thread (plan 1.4;
  #249 makes it atomic and has not been run under this job).
- Lock-order reports between locks that are not inside Berkeley DB. The framework's excerpt of a report does not name the locks. The CI job keeps the stderr and debug logs of failed tests as the `tsan-datadirs` artifact; read the full report there. One was a genuine inversion in the headers-first code: the message thread, holding a peer's `cs_vSend`, took `cs_vNodes` and inside it another peer's `cs_vSend`. Only that one thread did so, so it could not deadlock today; it is fixed in a separate change.
