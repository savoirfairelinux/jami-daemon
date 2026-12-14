# ADR-015: Support Silent Conversation Invitations

**Status:** Proposed
**Origin:** Contemporary
**Decision date:** Unknown
**Recorded:** 2026-12-11

## Context

Feeds are the motivating use case: a feed can automatically invite all
of its creator's contacts, and the creator may want those invitations to
arrive without an alert. The daemon records incoming requests and emits
`ConversationRequestReceived`, but the invitation currently has no way to
carry the sender's preference. Suppressing the event would also hide the
request from integrations that rely on it.

## Decision

- Let callers request silence when sending a conversation invitation,
  regardless of conversation mode or whether the invitation is sent at
  creation or later. The hint applies to each invitation, not to the
  conversation's shared metadata.
- When creating a feed configured to invite all contacts, let the inviter
  choose silence for both initial and future automatic invitations.
  Persist and sync this policy across the inviter's devices. Explicit
  invitations can choose independently.
- Carry the request as an optional `silent` boolean in the
  `application/invite+json` envelope. Only `silent: true` requests
  suppression; a missing or invalid flag leaves notification behavior
  unchanged. The hint cannot force an alert.
- Store the hint with the outgoing invitation and preserve it across
  device synchronization and passive resends. A new explicit invitation
  may carry a different value, subject to existing deduplication rules.
- Persist and synchronize the hint with the incoming request. Expose it
  through the request API and `ConversationRequestReceived` metadata.
- Clients and push services that understand `silent: true` must not alert
  the recipient. The invitation must still be delivered, the request
  event must still be emitted, and background processing must continue.

## Consequences

- Silent invitations remain visible and actionable. Authorization,
  membership, and request lifecycle rules are unchanged.
- Older components can ignore or lose the optional hint. A recipient can
  still receive and act on the invitation, but may see an alert.
