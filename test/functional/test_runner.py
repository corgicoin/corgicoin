#!/usr/bin/env python3
"""Run CorgiCoin functional tests (regtest).

    python3 test/functional/test_runner.py [--corgicoind PATH] [-j N] [test ...]

With no test names, runs every script in TESTS. Each test runs in its own
process with its own nodes, ports and temp dir, so they parallelize safely.
"""
import argparse
import itertools
import os
import random
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor
import threading

# Each test process gets a port window of its own (see free_port in test_framework.py): consecutive numbers from a random start,
# so the tests of one run never share a window (200 windows, ~170 tests), and two runs on one machine rarely line up.
_windows = itertools.count(random.randrange(200))
_windows_lock = threading.Lock()


def next_port_window():
    with _windows_lock:
        return next(_windows) % 200

HERE = os.path.dirname(os.path.abspath(__file__))

TESTS = [
    "feature_regtest_basics.py",
    "p2p_feefilter.py",
    "wallet_backup_untrusted.py",
    "wallet_importwallet_invalid.py",
    "rpc_logging.py",
    "feature_persist_mempool.py",
    "feature_zmq.py",
    "wallet_send.py",
    "wallet_send_many_young_inputs.py",
    "wallet_listtransactions.py",
    "wallet_notify_bounded.py",
    "wallet_sendmany_total.py",
    "wallet_change_position.py",
    "rpc_sighash_single.py",
    "wallet_lockunspent.py",
    "wallet_abandon.py",
    "wallet_conflicts.py",
    "wallet_dump.py",
    "wallet_backup.py",
    "rpc_hex_arguments_backup_safety.py",
    "rpc_bad_numeric_options.py",
    "wallet_import_range.py",
    "wallet_encryption.py",
    "wallet_autobackup.py",
    "wallet_sethdseed_replaced.py",
    "wallet_owner_only.py",
    "wallet_accounting.py",
    "wallet_sqlite.py",
    "wallet_sqlite_migrate_crash.py",
    "wallet_salvage.py",
    "wallet_bad_pool_record.py",
    "wallet_encrypt_slack.py",
    "wallet_rescan_damaged.py",
    "wallet_rewrite_safety.py",
    "wallet_rewrite_orig_zeroed.py",
    "wallet_relock_during_topup.py",
    "wallet_unlock_timeout.py",
    "wallet_upgrade_fixtures.py",
    "feature_block_sync.py",
    "feature_loadblock_missing.py",
    "feature_loadblock_damaged_record.py",
    "p2p_network_rpcs.py",
    "p2p_ping_timeout.py",
    "p2p_getheaders_auxpow.py",
    "p2p_auxpow_refetch.py",
    "p2p_bad_subver.py",
    "p2p_subver_race.py",
    "p2p_truncated_version.py",
    "p2p_maxconnections.py",
    "p2p_resource_limits.py",
    "p2p_disconnected_buffers.py",
    "p2p_socks5_hostile.py",
    "p2p_socks5_stalled.py",
    "p2p_message_fuzz.py",
    "p2p_local_address.py",
    "p2p_log_injection.py",
    "p2p_orphan_limits.py",
    "p2p_upload_target.py",
    "p2p_getblocks_flood.py",
    "feature_chainstate_catchup.py",
    "feature_chainstate_random.py",
    "feature_chainstate_recover.py",
    "feature_coinsvalidate_blocks.py",
    "feature_signature_variants.py",
    "feature_chainstate_stale.py",
    "rpc_getworkex_coinbase.py",
    "p2p_headers_first.py",
    "p2p_headers_first_reorg.py",
    "p2p_headers_first_oldpeer.py",
    "p2p_headers_first_latepeer.py",
    "p2p_headers_first_limits.py",
    "p2p_headers_first_minwork.py",
    "p2p_headers_first_forkscore.py",
    "p2p_headers_first_rerequest.py",
    "p2p_headers_first_stalls.py",
    "p2p_headers_first_badcopy.py",
    "rpc_createauxblock.py",
    "rpc_createauxblock_cache.py",
    "feature_auxpow.py",
    "feature_index_write_failure.py",
    "feature_addrdb_write_failure.py",
    "rpc_mempool_verify.py",
    "rpc_gettxout.py",
    "feature_disk_integrity.py",
    "rpc_getblock_verbose.py",
    "rpc_rawtransaction.py",
    "rpc_tx_hex_strict.py",
    "rpc_small_fixes.py",
    "rpc_mining_info.py",
    "feature_storage_housekeeping.py",
    "rpc_submitblock.py",
    "rpc_pool_features.py",
    "rpc_wait_for_block.py",
    "rpc_getblocktemplate.py",
    "rpc_gbt_mintime.py",
    "mining_feerate_blocks.py",
    "rpc_gettxoutsetinfo.py",
    "mining_getwork.py",
    "rpc_http_protocol.py",
    "wallet_listtransactions_paging.py",
    "rpc_estimatefee.py",
    "rpc_amount_decimals.py",
    "rpc_testmempoolaccept.py",
    "rpc_prioritisetransaction.py",
    "rpc_mempool_policy.py",
    "rpc_rpcauth.py",
    "rpc_ssl_idle_timeout.py",
    "p2p_anchors.py",
    "p2p_addr_limits.py",
    "p2p_addr_not_routable.py",
    "p2p_addr_ipv4_reachable.py",
    "rpc_argument_fuzz.py",
    "rpc_json_key_limit.py",
    "rpc_rawtx_txid_length.py",
    "rpc_rpcwhitelist.py",
    "rpc_standard_signatures.py",
    "rpc_invalidateblock.py",
    "rpc_invalidateblock_deep.py",
    "wallet_hd_encryption.py",
    "rpc_multisig_limits.py",
    "rpc_hostile_inputs.py",
    "wallet_hd_phrase.py",
    "wallet_hd_version_gate.py",
    "wallet_scrypt_kdf.py",
    "wallet_tx_hash_mismatch.py",
    "wallet_hd_restore.py",
    "wallet_hd_lock_secrets.py",
    "wallet_hdseed_index.py",
    "wallet_hdseed_atomic.py",
    "rpc_http_auth.py",
    "rpc_limits.py",
    "rpc_http_refused_body.py",
    "rpc_http_limits.py",
    "rpc_batch_limit.py",
    "rpc_hash_arguments.py",
    "rpc_shutdown_keepalive.py",
    "feature_shutdown_exit.py",
    "rpc_cookie_auth.py",
    "rpc_config_hardening.py",
    "rpc_slow_request.py",
    "rpc_failed_block.py",
    "p2p_refused_block_inv.py",
    "feature_checkpoint_fork.py",
    "rpc_getblockhash_walk.py",
    "rpc_mempool_cap.py",
    "rpc_mempool_conflict_block.py",
    "rpc_sendrawtransaction_reason.py",
    "mining_builtin.py",
    "p2p_free_relay_limit.py",
    "p2p_tx_padding.py",
    "p2p_locator_limit.py",
    "p2p_getheaders_rate.py",
    "rpc_mempool_conflict_multi.py",
    "rpc_rbf_replacement_rules.py",
    "rpc_mempool_chain_limits.py",
    "rpc_rbf_full_pool.py",
    "rpc_rbf_unknown_fee.py",
    "wallet_bumpfee_edges.py",
    "wallet_maxtxfee.py",
    "wallet_notify.py",
    "wallet_startup_blocks_arriving.py",
    "tool_makeseeds.py",
    "feature_init_error.py",
    "feature_blockfile_damage.py",
    "feature_reindex.py",
    "p2p_inbound_group.py",
    "p2p_foreign_peer.py",
    "p2p_alerts_retired.py",
    "feature_bootstrap_export.py",
    "feature_blockfile_sync.py",
    "feature_deferred_block_sync.py",
    "rpc_minimum_chain_work.py",
    "rpc_reorg_postponed.py",
    "feature_maxreorgdepth.py",
    "feature_reorgdepth_restart.py",
    "feature_reorg_mempool.py",
    "rpc_big_block_locks.py",
    "wallet_rbf.py",
    "wallet_commit_dryrun.py",
    "rpc_observability.py",

    "rpc_metrics.py",
    "wallet_watchonly.py",
    "wallet_verify.py",
    "wallet_check_startup.py",
    "wallet_backup_encrypted.py",
    "wallet_key_metadata.py",
    "wallet_import_keeps_label.py",
    "wallet_fundraw.py",
    "wallet_fundraw_multisig.py",
    "wallet_backup_crafted.py",
    "wallet_backup_user_tmp.py",
    "wallet_downgrade_compat.py",
    "wallet_phrase_restore_backup.py",
    "feature_cross_binary.py",   # skips itself unless a second build is given (--alt-corgicoind / $CORGICOIND_ALT)
    "feature_mainnet_start.py",
    "feature_daemon_lock.py",
    "feature_datadir_mode.py",
]


def run(name, binary, retries=0, skip_code=None):
    """Run one test. A failure is run again up to `retries` times; the result says how many runs it took (1 = first time)."""
    start = time.time()
    for attempt in range(1, retries + 2):
        env = dict(os.environ, CORGI_TEST_PORT_WINDOW=str(next_port_window()))
        proc = subprocess.run([sys.executable, os.path.join(HERE, name), "--corgicoind", binary],
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=env)
        if proc.returncode in (0, skip_code):
            break
    return name, proc.returncode, time.time() - start, proc.stdout, attempt


def unlisted_tests():
    """Scripts that can be run (they have a __main__ guard) but are not in TESTS, so would never run in CI."""
    found = []
    for f in sorted(os.listdir(HERE)):
        if f.endswith(".py") and f != os.path.basename(__file__) and f not in TESTS:
            with open(os.path.join(HERE, f), encoding="utf-8") as fh:
                if "__main__" in fh.read():
                    found.append(f)
    return found


def main():
    sys.path.insert(0, HERE)
    from test_framework import SKIP_EXIT_CODE, default_binary
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("tests", nargs="*", help="test scripts to run (default: all)")
    p.add_argument("--corgicoind", default=os.environ.get("CORGICOIND", default_binary()))
    p.add_argument("-j", "--jobs", type=int, default=4)
    p.add_argument("--rerun-failed", type=int, default=0, metavar="N",
                   help="run a failing test again up to N times; one that then passes is reported as FLAKY (and does not fail the run)")
    args = p.parse_args()
    binary = os.path.abspath(args.corgicoind)
    unlisted = unlisted_tests()
    if unlisted:
        sys.exit("test scripts missing from TESTS (add them, or drop the __main__ guard if they are helpers): %s"
                 % ", ".join(unlisted))
    tests = args.tests or TESTS
    for t in tests:
        if not os.path.isfile(os.path.join(HERE, t)):
            sys.exit("unknown test: %s" % t)

    print("Running %d functional tests against %s" % (len(tests), binary), flush=True)
    failed = []
    skipped = []
    flaky = []
    durations = []
    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        for name, rc, secs, out, attempts in pool.map(lambda t: run(t, binary, args.rerun_failed, SKIP_EXIT_CODE), tests):
            if rc == SKIP_EXIT_CODE:
                status = "SKIP"
                skipped.append(name)
            else:
                status = "PASS" if rc == 0 else "FAIL"
                if rc == 0 and attempts > 1:
                    status = "FLAKY"
                    flaky.append("%s (passed on run %d)" % (name, attempts))
            durations.append((secs, name))
            print("  %-28s %s  %5.1fs" % (name, status, secs), flush=True)
            if rc not in (0, SKIP_EXIT_CODE):
                failed.append(name)
                print("\n".join("      " + line for line in out.rstrip().splitlines()), flush=True)
    if flaky:
        print("FLAKY (failed, then passed on a rerun; these need looking at):")
        for line in flaky:
            print("  " + line)
    print("slowest:", ", ".join("%s %.0fs" % (n, s) for s, n in sorted(durations, reverse=True)[:5]))
    print("%d/%d passed%s" % (len(tests) - len(failed) - len(skipped), len(tests),
                           (", %d skipped" % len(skipped)) if skipped else ""))
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
