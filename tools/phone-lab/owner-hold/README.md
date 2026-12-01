# Owner-hold discovery regression

The portable phone-lab draft #398 does not yet enforce OWNER_HOLD at device
resolution. The deployed helper also had a lock-only check: read-only ddc
commands and cross-phone Steam checks could still resolve a held device.
Additionally, mDNS fallback could query arbitrary connected wireless endpoints
for their serial number, including a reserved phone.

The patch applies to #398's lib.sh at 86d02e70, not to main (which does not yet
contain that helper). It refuses held phone resolution before any ADB I/O,
checks the hold before acquiring a lock, and avoids probing unidentified
wireless endpoints whenever any phone is held. Named mDNS advertisements for
an allowed device still work. This intentionally fails closed when the only
way to resolve an allowed phone would be to interrogate an unknown endpoint.

In a disposable checkout of #398, apply lib-owner-hold.patch from the repository
root, then run:

    python3 tools/phone-lab/owner-hold/test_discovery.py tools/phone-lab/bin/lib.sh

The test uses exclusively synthetic ADB endpoints and temporary state. It
asserts zero ADB calls for held phone resolution and lock acquisition, exact
allowed-device discovery while a hold exists, and preservation of the ordinary
fallback when no hold exists. No real device is required.

Existing running processes that already sourced an older helper are outside
this change's protection; do not start hardware jobs until their ownership
and session safety have been independently established. This patch does not
relax Steam serialization, foreground, thermal, or restoration checks.
