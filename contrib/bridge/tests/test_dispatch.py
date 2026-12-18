"""Tests for process_burn: routes a Burn to the right partner's dispatcher
and records the outcome in State.

The dispatch flow is at-most-once: a 'pending' marker is written before the
Solana RPC call, so a crash between submission and result-recording is
recoverable (manually) without double-sending."""
from decimal import Decimal
from unittest.mock import Mock

import pytest

from solders.keypair import Keypair
from solders.pubkey import Pubkey

import bridge


def _make_partner(tag="CORG", reward_ratio="1.0"):
    return bridge.Partner(
        tag=tag,
        token_mint=Pubkey.from_string("8xudSD6kdeFu1nu5sEiy9zBm2iYhKnnsZfyfF6HGyPq4"),
        decimals=6,
        reward_ratio=Decimal(reward_ratio),
        treasury=Keypair(),
    )


def _make_burn(partner_tag="CORG", amount="1.0"):
    return bridge.Burn(
        txid="86f3c2186d65928888ad367631a020f05d83bb32e64ba8edd9510731c17e3990",
        height=18391,
        partner=partner_tag,
        sol_dest=Pubkey.from_string("DE8VHxymDpMupVuz8vaWhj8k9uGowXbj4kKQ7dxqc1XP"),
        amount_corg=Decimal(amount),
    )


def test_known_partner_dispatches_and_records(tmp_path):
    partner = _make_partner()
    burn = _make_burn()
    dispatcher = Mock()
    dispatcher.send_reward.return_value = "fake-sol-sig"
    state = bridge.State(tmp_path / "state.json")

    bridge.process_burn(burn, {"CORG": partner}, dispatcher, state)

    dispatcher.send_reward.assert_called_once()
    args = dispatcher.send_reward.call_args.args
    assert args[0] is partner
    assert args[1] == burn.sol_dest
    assert args[2] == Decimal("1.0")  # 1.0 CORG * 1.0 ratio

    entry = state.processed[burn.key]
    assert entry["status"] == "dispatched"
    assert entry["partner"] == "CORG"
    assert entry["sol_sig"] == "fake-sol-sig"


def test_unknown_partner_is_recorded_as_skipped(tmp_path):
    burn = _make_burn(partner_tag="WHAT")
    dispatcher = Mock()
    state = bridge.State(tmp_path / "state.json")

    bridge.process_burn(burn, {}, dispatcher, state)

    dispatcher.send_reward.assert_not_called()
    entry = state.processed[burn.key]
    assert entry["status"] == "skipped_unknown_partner"
    assert entry["partner"] == "WHAT"


def test_dispatch_failure_records_dispatch_error(tmp_path):
    """When dispatch raises, process_burn must record 'dispatch_error' so the
    next tick treats the txid as already_processed and refuses to re-dispatch.
    Operator must reconcile manually (the alternative — auto-retry — could
    double-send if the original RPC actually landed on Solana before the
    client error)."""
    partner = _make_partner()
    burn = _make_burn()
    dispatcher = Mock()
    dispatcher.send_reward.side_effect = RuntimeError("treasury empty")
    state = bridge.State(tmp_path / "state.json")

    bridge.process_burn(burn, {"CORG": partner}, dispatcher, state)

    entry = state.processed[burn.key]
    assert entry["status"] == "dispatch_error"
    assert "treasury empty" in entry["error"]
    assert entry["partner"] == "CORG"
    # already_processed must return True so reprocess on restart is blocked
    assert state.already_processed(burn.key)


def test_pending_recorded_before_dispatch(tmp_path):
    """The 'pending' marker must hit disk BEFORE send_reward is called —
    otherwise a crash mid-RPC could leave no marker and re-dispatch on restart."""
    partner = _make_partner()
    burn = _make_burn()
    state = bridge.State(tmp_path / "state.json")
    captured = {}

    def capture_state_at_dispatch(*_args, **_kwargs):
        # Re-read state.json from disk to verify the pending record was saved,
        # not just held in memory.
        reloaded = bridge.State(tmp_path / "state.json")
        captured["status"] = reloaded.processed.get(burn.key, {}).get("status")
        return "fake-sig"

    dispatcher = Mock()
    dispatcher.send_reward.side_effect = capture_state_at_dispatch

    bridge.process_burn(burn, {"CORG": partner}, dispatcher, state)

    assert captured["status"] == "pending"
    assert state.processed[burn.key]["status"] == "dispatched"


def test_reward_ratio_scales_payout(tmp_path):
    partner = _make_partner(reward_ratio="2.5")
    burn = _make_burn(amount="4.0")
    dispatcher = Mock()
    dispatcher.send_reward.return_value = "sig"
    state = bridge.State(tmp_path / "state.json")

    bridge.process_burn(burn, {"CORG": partner}, dispatcher, state)

    assert dispatcher.send_reward.call_args.args[2] == Decimal("10.0")


def test_a_burn_over_the_per_burn_limit_is_not_paid(tmp_path):
    partner = _make_partner()
    partner = bridge.Partner(tag=partner.tag, token_mint=partner.token_mint, decimals=6, reward_ratio=Decimal("1.0"),
                             treasury=partner.treasury, max_reward_per_burn=Decimal("10"))
    burn = _make_burn(amount="1000")
    dispatcher = Mock()
    state = bridge.State(tmp_path / "state.json")

    bridge.process_burn(burn, {"CORG": partner}, dispatcher, state)

    dispatcher.send_reward.assert_not_called()
    assert state.processed[burn.key]["status"] == "over_limit"


def test_the_daily_total_is_enforced(tmp_path):
    base = _make_partner()
    partner = bridge.Partner(tag=base.tag, token_mint=base.token_mint, decimals=6, reward_ratio=Decimal("1.0"),
                             treasury=base.treasury, max_reward_per_day=Decimal("10"))
    dispatcher = Mock()
    dispatcher.send_reward.return_value = "sig"
    state = bridge.State(tmp_path / "state.json")

    first = bridge.Burn(txid="aa" * 32, height=1, partner="CORG", sol_dest=_make_burn().sol_dest, amount_corg=Decimal("6"))
    second = bridge.Burn(txid="bb" * 32, height=2, partner="CORG", sol_dest=_make_burn().sol_dest, amount_corg=Decimal("6"))
    bridge.process_burn(first, {"CORG": partner}, dispatcher, state)
    bridge.process_burn(second, {"CORG": partner}, dispatcher, state)

    assert state.processed[first.key]["status"] == "dispatched"
    assert state.processed[second.key]["status"] == "over_limit"
    assert dispatcher.send_reward.call_count == 1


def test_a_submitted_but_unconfirmed_reward_is_not_called_dispatched(tmp_path):
    partner = _make_partner()
    burn = _make_burn()
    dispatcher = Mock()
    dispatcher.send_reward.side_effect = bridge.DispatchUnconfirmed("the-signature")
    state = bridge.State(tmp_path / "state.json")

    bridge.process_burn(burn, {"CORG": partner}, dispatcher, state)

    entry = state.processed[burn.key]
    assert entry["status"] == "unconfirmed"
    assert entry["sol_sig"] == "the-signature"
    # and it is not paid again by a later scan
    assert state.already_processed(burn.key)


def _dispatcher_with(confirm_result):
    from solders.hash import Hash
    from solders.signature import Signature
    client = Mock()
    client.get_latest_blockhash.return_value.value.blockhash = Hash.default()
    client.send_transaction.return_value.value = Signature.default()
    client.confirm_transaction.return_value = confirm_result
    dispatcher = bridge.SolanaDispatcher(client)
    dispatcher._account_exists = lambda address: True
    return dispatcher


def test_a_final_transaction_that_failed_on_chain_is_not_a_payment():
    """Finalized is not succeeded: a failed transaction is final too and paid nothing."""
    dispatcher = _dispatcher_with(Mock(value=[Mock(err="InstructionError(0, Custom(1))")]))
    with pytest.raises(RuntimeError, match="failed on chain"):
        dispatcher.send_reward(_make_partner(), _make_burn().sol_dest, Decimal("1"))


def test_a_final_transaction_with_no_error_is_a_payment():
    dispatcher = _dispatcher_with(Mock(value=[Mock(err=None)]))
    assert dispatcher.send_reward(_make_partner(), _make_burn().sol_dest, Decimal("1"))


def test_no_status_after_confirming_is_unconfirmed():
    dispatcher = _dispatcher_with(Mock(value=[None]))
    with pytest.raises(bridge.DispatchUnconfirmed):
        dispatcher.send_reward(_make_partner(), _make_burn().sol_dest, Decimal("1"))


def test_a_burn_below_the_minimum_is_not_paid(tmp_path):
    partner = bridge.Partner(**{**_make_partner().__dict__, "min_burn_corg": Decimal("5")})
    dispatcher = Mock()
    state = bridge.State(tmp_path / "state.json")
    burn = _make_burn(amount="4.9")
    bridge.process_burn(burn, {"CORG": partner}, dispatcher, state)
    dispatcher.send_reward.assert_not_called()
    assert state.processed[burn.key]["status"] == "below_minimum"


def test_the_reward_names_its_burn_and_low_sol_is_alerted_once(tmp_path, monkeypatch):
    alerts = []
    monkeypatch.setattr(bridge, "alert", alerts.append)
    bridge._low_on_sol.clear()
    dispatcher = Mock()
    dispatcher.send_reward.return_value = "sig"
    dispatcher.sol_balance.return_value = Decimal("0.01")
    state = bridge.State(tmp_path / "state.json")
    for amount in ("1", "2"):
        burn = bridge.Burn(**{**_make_burn(amount=amount).__dict__, "vout": int(amount)})
        bridge.process_burn(burn, {"CORG": _make_partner()}, dispatcher, state)
        assert dispatcher.send_reward.call_args.kwargs["memo"] == "corg-burn:" + burn.key
    assert len(alerts) == 1 and "SOL" in alerts[0]


def test_only_one_process_holds_the_state(tmp_path):
    first = bridge.StateLock(tmp_path / "state.json")
    with pytest.raises(SystemExit, match="held by another"):
        bridge.StateLock(tmp_path / "state.json")
    first.release()
    bridge.StateLock(tmp_path / "state.json").release()
