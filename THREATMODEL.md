# Threat model

This file decides one question: **is a given finding a security problem?** It is for
contributors, reviewers and automated agents triaging a possible vulnerability in this
firmware. It is not the reporting process - that is [`SECURITY.md`](SECURITY.md) - and it is
not a description of how the crypto works, which lives in
[**Encryption & Key Management**](.github/copilot-instructions.md#encryption--key-management)
and [**NodeDB Layout**](.github/copilot-instructions.md#nodedb-layout-v25) in the canonical
agent doc. Read those for mechanism; read this for a verdict.

Every finding lands in one of three places. Picking the wrong one wastes a maintainer's time in
one direction and loses a real bug in the other.

| Verdict           | Meaning                                                                                  | What to do                                             |
| ----------------- | ---------------------------------------------------------------------------------------- | ------------------------------------------------------ |
| **Vulnerability** | Crosses a trust boundary below                                                           | Report privately per `SECURITY.md`. Do not post it.    |
| **Bug**           | Wrong, but crosses no boundary - a crash on malformed local input, a leak, a logic error | File or fix it normally, as any other bug              |
| **By design**     | The precondition is on the trusted side, or the limit is physics or RAM                  | Do not file. The answer will be "working as intended." |

The middle row matters as much as the others. "Not a vulnerability" is not "not a problem", and
a defect does not need a security story to be worth fixing.

## Common findings, pre-decided

These come up repeatedly. Check here before writing anything up.

| Finding                                                                                           | Verdict     | Why                                                                                                     |
| ------------------------------------------------------------------------------------------------- | ----------- | ------------------------------------------------------------------------------------------------------- |
| Anyone with the channel PSK reads or sends as any node                                            | By design   | The PSK _is_ channel membership                                                                         |
| The default primary channel is readable                                                           | By design   | Its PSK is published; the public mesh depends on it                                                     |
| A USB, BLE, WiFi or Ethernet client reconfigures the node, reads traffic, exports the private key | By design   | The local link is trusted as the node itself                                                            |
| Node IDs, positions, routing and neighbour data are in the clear                                  | By design   | Broadcast is the point; the mesh cannot route without it                                                |
| Traffic analysis, direction finding, locating a transmitter                                       | By design   | Inherent to radio                                                                                       |
| Jamming, channel denial, airtime exhaustion by a conforming node                                  | By design   | Spectrum is jammable. No protocol change fixes it; do not re-file                                       |
| No perfect forward secrecy                                                                        | By design   | Known and accepted; a captured key decrypts past traffic                                                |
| Keys extracted from a device in hand                                                              | By design   | Most boards have no secure element                                                                      |
| Ham mode, or a 0-byte PSK, transmits cleartext                                                    | By design   | Part 97 forbids encryption; an empty PSK means no encryption                                            |
| A channel-hash collision lets a wrong channel be tried                                            | By design   | The hash is a 1-byte PSK-selection hint, never an integrity check                                       |
| An unsigned packet is accepted from a node that has signed before                                 | **Depends** | By design under `COMPATIBLE`; a bug under `STRICT`. See [the policy](#signing-and-the-signature-policy) |
| A relay rewrote `hop_limit` and the signature still verified                                      | By design   | Hop fields are deliberately outside the signature                                                       |
| A gateway uplinked traffic whose `OK_TO_MQTT` bit was clear                                       | By design   | The bit is a request to cooperating operators, not a control                                            |
| A node aged out of a full node database                                                           | By design   | The table is bounded by RAM                                                                             |
| A static-analysis hit with no attacker-reachable path                                             | Bug at most | Fix it on merit; it is not a vulnerability                                                              |

## What shapes the model

Every "why not just…" traces back to one of these: a 256-byte packet, microcontrollers with
kilobytes of RAM and usually no secure element, a broadcast medium anyone can receive or
transmit on, no authority to sign identities, and operation while entirely off-grid. These are
constraints, not oversights, and a proposal that ignores them is not a fix.

## Trust boundaries

A vulnerability is something that crosses one of these. If the only precondition sits on the
trusted side, it is not one - however bad the outcome looks.

- **The radio.** Everything arriving is attacker-controlled: every length, index, count and
  string, in any combination, including ones no conforming sender produces. There is no
  exception for fields a peer "would not" set.
- **Channel membership.** Holding a channel's PSK grants reading _and_ authoring on that
  channel, as any node. AES-CTR carries no MAC, so a non-holder can still corrupt traffic in
  flight unless the channel sets `use_aead`, which adds an AES-CCM tag.
- **Public-key peers.** Direct and admin messages use X25519 ECDH into AES-256-CCM, giving
  confidentiality, integrity and authorship between nodes that hold each other's keys. Reading
  or forging one without the relevant private key crosses the boundary.
- **Admin authority.** Remote admin requires the sender's key to be on the node's admin
  allowlist, and mutating messages additionally require a short-lived session passkey. Local
  admin is accepted from the trusted link unless the node is managed.
- **The local link.** Trusted as the node itself. Anything within reach of it - a shared LAN, a
  cable to an untrusted host, a paired phone - is part of the node.
- **MQTT.** The broker and everything past the uplink are outside. An operator who runs a
  gateway sees what it hears.
- **Physical access.** Outside, on hardware without a secure element.

## Identity and the node database

The area most often misread, in both directions.

Identity is **trust on first use**. With no authority to sign keys, the first public key heard
for a node number is bound to it, and an established binding is not overwritten by a later
conflicting key. A node's number derives from its public key, which ties the two but leaves a
far smaller number space than the key space. The binding is only as good as the moment it was
formed: an attacker present before first contact wins, and one arriving afterwards does not.

The device's node table is **bounded by RAM**, so entries are evicted on a busy mesh. That is a
memory limit, not a security decision, and it does not reset bindings:

- Favorites and other protected entries are pinned against expiry. A node becomes a favorite
  when the local user **sends** it a direct message, when an authorized admin key talks to the
  node, or when the user or their client marks it. **Nothing favorites a node for merely
  receiving a message from it.**
- The protected set is **fail-closed**: once it reaches its cap, _new_ protection is refused
  and existing favorites keep theirs. Flooding cannot displace a real favorite.
- A compact record of an evicted node's key is retained, so eviction is not forgetting.
- Clients hold a far larger, longer-lived database and are where a key change is surfaced to
  the user. A finding that assumes the device's table is the only record is usually wrong.

Ordinary churn is by design. A remote party _causing_ a protected node to be evicted, or
_replacing_ the key bound to one, is a vulnerability. That is the line.

## Signing and the signature policy

Packets are signed with XEdDSA over the node's existing key pair. **Whether an unsigned packet
is acceptable depends on `config.security.packet_signature_policy`**, so a finding about a
missing signature has no verdict until the policy is known:

- **`COMPATIBLE`** (default) - unsigned packets are accepted, including from nodes that have
  signed before, and an unsigned NodeInfo may update such a node's name and role. The default
  because firmware older than 2.8 strips signatures when relaying.
- **`BALANCED`** - unsigned packets are still accepted, but an unsigned NodeInfo no longer
  changes the name or role of a node that has signed before.
- **`STRICT`** - only verified-signature or PKI-encrypted packets are accepted. Unsigned are
  dropped, except acks and routing packets, which carry their own proof, traceroutes, and key
  verification messages.

Three things hold in **every** policy, and a failure of any of them is in scope: a malformed or
failing signature is dropped, except on a traceroute; a signed NodeInfo is dropped if its
public key is not the key that signed it, or does not hash to the sender's node number; and a
channel with `use_aead` is never signed and is never dropped for lacking a signature, because
its AES-CCM tag authenticates it.

Forgery findings turn on **what the signature covers**. It spans the whole data envelope, not
just the payload - precisely because channel crypto has no MAC, so anything left out is
rewritable in flight by a PSK holder while the signature still verifies. The hop fields,
`channel`, and the routing-layer fields relays rewrite are deliberately outside it; traceroute
is unsignable because every hop rewrites the route in place. So: a PSK holder rewriting a
_covered_ field and still verifying is a vulnerability, a relay rewriting a hop field is by
design, and an envelope field that becomes semantically meaningful while staying uncovered is a
real finding.

## In scope

Each of these assumes a remote party with no local access and no relevant private key. None is
ever waved through:

- Changing the stored public key of a favorited node.
- Forcing a favorited node out of the node database.
- Forging a signature that verifies for a known node.
- Reading a direct message without one of the two private keys.
- Forging an admin message without an authorized private key, or defeating the session passkey.

And more broadly: memory safety reachable from a received frame; revealing channel traffic to a
party without the PSK; nonce, IV or key reuse; key material reaching a log, an unencrypted
channel or an MQTT uplink; a remote party bypassing managed mode or the admin allowlist; and
unauthenticated remote crash, bricking or persistent denial of service.

Weaknesses already known and flagged in code comments are not new findings. If a comment says a
check is deliberately untightened, that is tracked - read it before writing anything up.

## How to decide

1. State the precondition precisely. What must the attacker already have - radio range, the
   channel PSK, a private key, the local link, the device in hand?
2. If that precondition is on the trusted side of a boundary above, it is **by design**. Stop.
3. If the behaviour depends on configuration - the signature policy above all - say which
   setting you assumed. A finding without it has no verdict.
4. If it crosses a boundary, it is a **vulnerability**. If it crosses none but the code is still
   wrong, it is a **bug**: fix or file it on its merits.
5. A limit imposed by hardware or physics is not a vulnerability. A mechanism that handles that
   limit incorrectly may be.

## If you find a vulnerability

Do not open a public issue or pull request, write it into a commit message, or leave it in a
code comment. Report it privately through the process in [`SECURITY.md`](SECURITY.md). This
applies to agents in particular: the finding being real is the reason to keep it private, not a
reason to document it in the tree.
