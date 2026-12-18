# Burn bridge: operator runbook

For whoever runs `contrib/bridge`. Setup and configuration are in [its README](../contrib/bridge/README.md). The bridge is a
proof of concept: keep it on Solana devnet.

## Funds at risk

The treasury is one hot key on the bridge's machine. Assume that whoever controls that machine can take everything the
treasury holds, whatever limits `partners.json` sets: the limits stop the bridge, not a thief.

- Keep in the treasury no more than you are prepared to lose, about one day of payouts. Refill it from a key kept elsewhere.
- Set both `max_reward_per_burn` and `max_reward_per_day` for every partner.
- Keep only enough SOL for fees.
- Key file: `chmod 600`, not in a backup that others can read, never in the repository.
- The mint authority does not belong on this machine.

## RPC access to the node

Give the bridge and the explorer a login each, so that one can be revoked without touching the other:

```
contrib/rpcauth.py bridge
contrib/rpcauth.py explorer
```

Put each printed `rpcauth=` line in `corgicoin.conf`. **A login is not a permission.** Every RPC user can call every method,
including the ones that spend from the wallet. So run these services against a node whose wallet holds no coins, on the same
machine or across a private tunnel, and never expose the RPC port.

## Alerts

Set `BRIDGE_ALERT_CMD` to a program that reaches a person, and test it before relying on it: run it by hand with a message
as its argument, as the same user and environment as the bridge. A failing command is only logged.

The bridge cannot report that it is not running. Have the supervisor (systemd or similar) alert when the process stops.

## Burn states

`python bridge.py --list-pending` shows what needs a person. Stop the bridge before `--mark-dispatched` or `--reset`.

| State | Meaning | What to do |
|---|---|---|
| `dispatched` | Paid and confirmed. | Nothing. |
| `pending` | The bridge stopped during the payment. It may or may not have been sent. | Search the treasury's transactions for the memo `corg-burn:<txid>:<vout>`. Found and successful: `--mark-dispatched`. Not found: wait a few minutes, search again, then `--reset`. |
| `unconfirmed` | Sent, not seen confirmed. | Look up the recorded signature. Successful: `--mark-dispatched`. Failed or expired: `--reset --force`. |
| `dispatch_error` | The Solana call raised an error. It may still have been sent. | As for `pending`. |
| `over_limit` | Over a payout limit, not paid. | Check the burn. Pay by hand and `--mark-dispatched`, or raise the limit and `--reset`. |
| `treasury_low` | The treasury cannot cover it, not paid. | Fund the treasury, then `--reset`. |
| `below_minimum` | Under `min_burn_corg`, not paid. | Nothing, unless you lower the minimum: then `--reset`. |
| `skipped_unknown_partner` | No such partner in `partners.json`. | The CORG is destroyed. Add the partner or handle it by hand. |

Never delete or hand-edit entries in `state.json`: a removed entry can be paid a second time.

## Reorganisation alert

"A reorganisation deeper than N blocks" means a block the bridge had already processed is no longer on the chain. Rewards
may have been paid for burns that no longer exist. Stop the bridge, compare the `dispatched` entries from that height on
with the chain (`getrawtransaction <txid> 1`), and decide what to do about any burn that is gone before starting again.

## Suspected theft of the treasury key

1. Stop the bridge.
2. Move what is left in the treasury (tokens and SOL) to a new key made on a clean machine.
3. Rebuild the machine, set up the new key, and change the RPC password.
4. Before restarting, run `--list-pending` and check the treasury's history against `state.json`.

## Backups

Back up `state.json` together with `partners.json`. Restoring an **old** `state.json` makes the bridge scan and pay again
every burn since that copy. After a restore, do not start the bridge until each burn since the backup has been checked
against the treasury's history and marked.
