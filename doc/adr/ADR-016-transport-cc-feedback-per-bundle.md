# ADR-016: Own Transport-cc Feedback per BUNDLE Transport

**Status:** Accepted
**Origin:** Contemporary
**Decision date:** 2026-12-16
**Recorded:** 2026-12-16

## Context

The transport-cc draft uses one sequence counter per bundled transport
but leaves the media source SSRC of its feedback undefined. Under
ADR-015, each session consumes the feedback addressed to its own SSRC. The
receiver alternates feedback between its audio and video sessions, so
the video controller sees part of it and under-measures the
acknowledged bitrate, which blocks increases. Moving reports between
sessions instead depends on the addressed session's reader, reorders
reports across threads, lets several video controllers compete for
them, and applies a combined audio and video estimate to video alone.

## Decision

- The BUNDLE transport parses `transport-cc` feedback once, in arrival
  order, at dispatch.
- Bundled DTLS-SRTP sessions share their keys, so the transport
  decrypts incoming SRTCP before dispatching it.
- One controller per bundle estimates the combined audio and video
  bitrate. A change of feedback media SSRC does not reset it; a new
  transport gets a new controller.
- Sessions that adapt share the estimate minus the measured rate of the
  others: each gets its minimum, then the rest is split equally up to
  each maximum.
- A video session that did not negotiate `transport-cc` keeps REMB and
  receiver reports.
- Sessions that are not bundled keep a controller per session.

## Consequences

- Feedback handling no longer depends on which session it is addressed
  to or which threads read RTCP.
- SRTCP decryption and its replay window move from each session to the
  transport.

## References

- [ADR-015](ADR-015-transport-wide-congestion-control.md)
- [Transport-wide congestion control draft](https://datatracker.ietf.org/doc/html/draft-holmer-rmcat-transport-wide-cc-extensions-01)
