# Security Policy

## Supported Versions

| Version | Supported |
| ------- | --------- |
| 0.21.x  | :white_check_mark: |
| 0.20.x  | Until block 3,578,500 (fork enforcement, about 31 January 2027); upgrade to 0.21.0 |
| < 0.20  | :x: |

## Reporting a Vulnerability

Send security reports by email to **rottenc@protonmail.com** (not for support questions).

Please do not open a public GitHub issue, pull request or forum post for a vulnerability
before it is fixed.

Include, where you can:

- the affected component (omegad, omega-qt, omegagateway, the Omega app) and version;
- what an attacker can do, and what they need (network peer, RPC access, a crafted message or transaction);
- steps or a proof of concept to reproduce it;
- whether it is already known to others.

Proton Mail encrypts mail between Proton accounts end to end. If you need to send sensitive
details from another provider, ask for a PGP key in a first message without the details.

When a reported bug is reachable on the live network, a narrow part of the affected feature may
be switched off with the network kill switch while a fix is prepared, so the fix can follow
without the bug being exploited in the meantime. See [killswitch.md](killswitch.md).
