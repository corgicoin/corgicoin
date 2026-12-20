# Which versions are supported

## The policy

| You run | Stays on the chain | Open to the `getheaders` crash | Gets fixes |
|---|---|---|---|
| the latest release | yes | no | yes |
| v4.10.0.0 or later, not the latest | yes | no | no: upgrade |
| v4.7.0.0 to v4.9.0.0 | yes | **yes** | no: upgrade now |
| before v4.7.0.0 | **no** | **yes** | no: upgrade now |

- Only the latest release gets fixes. There is no long-term support branch.
- Before v4.7.0.0 a node cannot validate a spend of a merged-mined block reward, so it leaves the chain.
- Before v4.10.0.0 a single `getheaders` message crashes the node
  ([GHSA-m4qq-w45q-8q92](https://github.com/corgicoin/corgicoin/security/advisories/GHSA-m4qq-w45q-8q92)).

## What a node asks of its peers

A node accepts any peer that announces protocol version 209 or higher (`MIN_PROTO_VERSION`). It does not disconnect old releases.

The protocol version cannot separate the releases that crash from the ones that do not: v4.9.0.0 and v4.10.0.0 both announce
70001. The next value in use is 70014, so requiring it would also cut off v4.10.0.0. From v4.15.0.0 a node sends `getheaders` only to
peers at 70014 or higher, so it does not crash older ones itself.

Raising `MIN_PROTO_VERSION` splits old nodes from new ones. Do it only in a release that says so in its notes, after the releases
it cuts off have been unsupported for a while.

## With each release

1. Update the table above and the one in [SECURITY.md](../SECURITY.md).
2. If the release fixes something an earlier one can be attacked with, say in its notes which versions are affected.
3. If it changes consensus, give the height or time it takes effect and the oldest version that follows the chain afterwards.
