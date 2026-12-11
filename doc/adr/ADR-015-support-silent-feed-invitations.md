# ADR-015: Support Silent Feed Invitations

**Status:** Proposed
**Origin:** Contemporary
**Decision date:** Unknown
**Recorded:** 2026-12-11

## Context

When a publisher invites people to a feed, they may want the invitation
to appear in the recipients' feed lists without interrupting them with an
alert. Today the daemon records new requests and emits
`ConversationRequestReceived`; each client decides whether to notify the
user. The sender's choice must reach the recipient's devices without
suppressing the request event that makes the invite visible in-app.

## Decision

- Scope the notification choice to one explicit batch of feed invitations
  and its selected recipients, not to the feed permanently. Automatic
  invitations, requests generated locally after leaving a feed, and
  non-feed invitations keep their existing behavior.
- Carry an optional `silent` boolean in the `application/invite+json`
  envelope, separate from the feed's shared metadata. Only `silent: true`
  requests suppression; missing or invalid values use existing behavior.
  Keep the existing invite API behavior for callers that do not supply a
  choice. The flag does not affect authorization or membership.
- Store the choice with the publisher's per-recipient invitation timestamp
  and synchronize them together between the publisher's devices. Passive
  resends reuse both values. An explicit re-invitation can carry a new
  choice, but must follow existing deduplication: it does not replace a
  pending invite or alert an existing follower, and must be newer than a
  prior decline to reopen the request.
- Persist the flag with the recipient's request, preserve it during request
  synchronization, and expose it in the request API and
  `ConversationRequestReceived` metadata. The daemon still saves and
  emits new silent requests normally. Recipients can see, accept, or
  decline them as before.
- Clients suppress user-visible alerts for silent invites. For other
  invites, recipient preferences, foreground rules, and OS permissions
  still apply. Any push path that displays an alert must honor the flag;
  transport and background wake-ups are unaffected.

## Consequences

- A new silent request remains discoverable in-app. The sender can request
  silence but cannot force an alert.
- Older components can ignore or lose the optional flag, so recipients
  may still see alerts in mixed-version deployments. Universal suppression
  requires support in the relevant daemon, client, and push paths.
- The change adds invitation metadata but does not change the feed
  repository format or the subscription and rejoin rules in
  [ADR-013](ADR-013-retain-feed-invitations-after-leaving.md).
