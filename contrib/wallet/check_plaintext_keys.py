#!/usr/bin/env python3
"""Count the unencrypted private keys that can still be read in a wallet.dat.

    check_plaintext_keys.py <copy of wallet.dat>

For an ENCRYPTED wallet the answer should be 0. Releases before the fix could leave keys from before the encryption in the unused
parts of the file. The file is only read, and no key is printed. An unencrypted wallet holds its keys in the clear by design.

A key is recognised by the DER header Berkeley DB wallets store it in, so a fragment that has lost its header is not counted.
Exit code: 0 none found, 1 found, 2 the file could not be read."""
import re
import sys

# DER ECPrivateKey: version 1, a 32-byte octet string (the secret), then the curve parameters ([0])
KEY = re.compile(rb"\x02\x01\x01\x04\x20(.{32})\xa0", re.DOTALL)


def plaintext_keys(data):
    """The number of different private keys readable in data."""
    return len(set(KEY.findall(data)))


def main(argv):
    if len(argv) != 2:
        print(__doc__)
        return 2
    try:
        with open(argv[1], "rb") as f:
            data = f.read()
    except OSError as e:
        print("cannot read %s: %s" % (argv[1], e))
        return 2
    found = plaintext_keys(data)
    print("unencrypted private keys readable in %s: %i" % (argv[1], found))
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
