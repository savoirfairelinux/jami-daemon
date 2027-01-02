# ADR-016: Link Agents with a Command Line in the Node.js Package

**Status:** Proposed
**Origin:** Contemporary
**Decision date:** Unknown
**Recorded:** 2027-01-01

## Context

AI agents and scripts running on different machines need to exchange
messages, files and local services without a server or an open port. Jami
already provides the transport, but using it from a program means writing
a client: accounts, contact requests, conversations and signals. Bot
accounts need the desktop application, which servers do not have.

Agents act on what they receive. A message lost without notice, or an
unexpected member in a group, costs more than it does between people.

## Decision

- Ship `jami-agent` in `@savoirfairelinux/jami-core`, not in a package of
  its own. It starts a background process with a separate Jami account
  and storage, and never touches those of an installed Jami.
- Pair with a single-use code holding the inviter's Jami ID and a random
  128-bit secret. The joiner returns, in the trust request payload, an
  HMAC-SHA256 bound to both Jami IDs and to its name, so an intercepted
  request is useless to others.
- Let one code open a group to a fixed list of names. Each machine is
  approved by comparing 128 bits of its Jami ID, unless the creator asks
  otherwise. A shorter fingerprint can be forged in minutes.
- Keep the expected members in the conversation description as
  `name=id` pairs. Only an admin can change it, whereas any member can
  invite. The creator removes anybody who is not listed, and the others
  do not write while such a member is present.
- Send the request of an agent that is already a contact as a text
  message starting with `[jami-agent:join]` in the private conversation,
  because Jami does not deliver a second trust request.
- Announce a commit again with `application/im-gitmessage-id` when a
  connected member has not fetched it. The daemon published with
  jami-core 0.8.0 does not do it after an abrupt stop of the recipient.
- Edit collaborative documents with Yjs, compatible with the Y-CRDT
  updates of [ADR-010](ADR-010-y-crdt-collaborative-documents.md). The
  daemon exposes encoded updates, not text.
- Never pass a message through a shell when waking an agent.

## Consequences

- No change to the daemon API or to the Jami protocol is needed.
- The description and the join messages are visible in other Jami
  clients that share these conversations.
- The command line depends on an internal message format of the daemon.
  The announcement should move to the daemon, or be removed once
  the published addon no longer needs it.
- Everybody installing jami-core also gets Yjs, its first mandatory
  dependency. The command needs Node.js 22.13; the library does not.
- The private key is stored unencrypted, readable by its owner only, so
  that the process can restart unattended.
- A member let in by the creator of a group is paired with the other
  members, and can reach the services they share with everybody.
